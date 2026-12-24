"""HTTP service of the skill executor.

SkillsFactory sends a skill chain with its package files and gets the result
of the static checks or of the package tests. The plane tools layer of the
controller runs skill calls. The service keeps no state: it writes the
packages to a private temporary folder for one request.

    POST /v1/check   {"chain": [package, ...], "inputSchema"?, "outputSchema"?}
    POST /v1/test    {"chain": [package, ...], "limits": {...}}
    POST /v1/run     {"chain": [package, ...], "arguments": {...},
                      "inputSchema": {...}, "outputSchema": {...},
                      "limits": {...}, "journal": [entry, ...]}
    GET  /v1/health

A package is {"skillId", "version", "entrypoint", "effects", "ctxGroups",
"files": [{"path", "contentBase64"}]}. The chain lists the versions from the
root skill to the checked or called skill. `/v1/run` answers the call outcome
(`Outcome.to_json()`) and `progress`: the stages that the program sent in
this run. The service has no backends: the run stops at the first operation
outside the groups `clock` and `random` with status `suspended` and the
pending operation. The caller does the operation, adds its entry to the
journal and sends the call again.

Every request except `/v1/health` needs the bearer token from
NAIM_SKILL_RUNNER_TOKEN. With NAIM_SKILL_RUNNER_REQUIRE_CGROUP=1 (a plane),
`/v1/run` and `/v1/test` answer 503 `cgroup_unavailable` until the call
cgroups work.
"""

from __future__ import annotations

import base64
import binascii
import hmac
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import threading
import time
from collections.abc import Callable
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

from .cgroups import DEFAULT_ROOT, CgroupManager, is_cgroup2, mount_cgroup2
from .checks import PACKAGE_LIMIT, check_package
from .runner import (LIBRARIES, JournalEntry, Limits, SkillPackage,
                     SkillRunner)
from .sandbox import BubblewrapLauncher
from .schema_validation import MAX_VALIDATION_SECONDS, validate
from .seccomp_filter import build_filter

RUNTIME = {"python": "3.13", "libraries": LIBRARIES}
BODY_LIMIT = 8 * 1024 * 1024
MAX_FILES = 200
PATH_PART = re.compile(r"^[A-Za-z0-9_.-]{1,100}$")
TOKEN_MIN_LENGTH = 32
READY_FILE = Path("/tmp/naim-ready")


class RequestError(ValueError):
    """The request is not valid. The message goes to the caller."""


def _reject_constant(name: str) -> Any:
    raise ValueError(f"{name} is not JSON data")


def _file_path(value: object) -> Path:
    if not isinstance(value, str) or len(value) > 200:
        raise RequestError("Invalid package file path")
    parts = value.split("/")
    if any(part in ("", ".", "..") or not PATH_PART.match(part)
           for part in parts):
        raise RequestError(f"Invalid package file path {value[:100]}")
    return Path(*parts)


def write_chain(chain: object, root: Path) -> list[SkillPackage]:
    """Write the package files of a request chain and return the packages."""
    if not isinstance(chain, list) or not 1 <= len(chain) <= 4:
        raise RequestError("The chain has 1 to 4 packages")
    packages = []
    for index, item in enumerate(chain):
        if not isinstance(item, dict):
            raise RequestError("Invalid package")
        skill_id, version = item.get("skillId"), item.get("version")
        entrypoint, effects = item.get("entrypoint"), item.get("effects")
        groups, files = item.get("ctxGroups"), item.get("files")
        if (not isinstance(skill_id, str) or not isinstance(version, int)
                or isinstance(version, bool) or not isinstance(entrypoint, str)
                or not _texts(effects) or not _texts(groups)
                or not isinstance(files, list) or len(files) > MAX_FILES):
            raise RequestError("Invalid package fields")
        directory = root / f"package-{index}"
        directory.mkdir(mode=0o700)
        total = 0
        for entry in files:
            if not isinstance(entry, dict):
                raise RequestError("Invalid package file")
            path = directory / _file_path(entry.get("path"))
            try:
                content = base64.b64decode(entry.get("contentBase64", ""),
                                           validate=True)
            except (binascii.Error, TypeError, ValueError) as error:
                raise RequestError("Invalid package file content") from error
            total += len(content)
            if total > PACKAGE_LIMIT:
                raise RequestError(f"The package of {skill_id} is too large")
            if path.exists():
                raise RequestError("A package file path repeats")
            path.parent.mkdir(parents=True, exist_ok=True, mode=0o700)
            path.write_bytes(content)
        egress = item.get("egress", [])
        if not isinstance(egress, list) or len(egress) > 4 or not all(
                isinstance(template, dict) for template in egress):
            raise RequestError("Invalid package egress")
        packages.append(SkillPackage(skill_id, version, entrypoint,
                                     frozenset(effects), directory,
                                     frozenset(groups), tuple(egress)))
    return packages


def _texts(value: object) -> bool:
    return isinstance(value, list) and all(isinstance(item, str)
                                           for item in value)


def check_chain(chain: list[SkillPackage],
                schemas: dict[str, Any]) -> dict[str, Any]:
    leaf = chain[-1]
    ancestors = tuple(package.skill_id for package in reversed(chain[:-1]))
    problems = [problem.to_json() for problem in
                check_package(leaf.directory, leaf.skill_id, leaf.entrypoint,
                              ancestors, leaf.ctx_groups)]
    deadline = time.monotonic() + MAX_VALIDATION_SECONDS
    for name in ("inputSchema", "outputSchema"):
        if name not in schemas:
            continue
        try:
            validate(schemas[name], deadline=deadline)
            continue
        except TimeoutError:
            message = "Schema validation timed out"
        except (ValueError, RuntimeError) as error:
            message = str(error)[:500]
        problems.append({"check": "schemas", "path": name, "line": 0,
                         "message": message})
    return {"passed": not problems, "problems": problems}


def _schema(request: dict[str, Any], name: str) -> dict[str, Any]:
    value = request.get(name)
    if not isinstance(value, dict):
        raise RequestError(f"{name} must be an object")
    return value


def run_call(runner: SkillRunner, chain: list[SkillPackage],
             request: dict[str, Any]) -> dict[str, Any]:
    """Run one call of a `/v1/run` request and return the response body."""
    arguments = request.get("arguments", {})
    journal = request.get("journal", [])
    limits = request.get("limits") or {}
    if not isinstance(arguments, dict) or not isinstance(journal, list) \
            or not isinstance(limits, dict):
        raise RequestError("arguments, journal and limits have invalid types")
    try:
        entries = [JournalEntry.from_json(item) for item in journal]
    except (KeyError, TypeError, AttributeError) as error:
        raise RequestError("Invalid journal entry") from error
    progress: list[dict[str, Any]] = []
    runner.on_progress = lambda stage, percent: progress.append(
        {"stage": stage, "percent": percent})
    outcome = runner.run(chain, arguments,
                         input_schema=_schema(request, "inputSchema"),
                         output_schema=_schema(request, "outputSchema"),
                         limits=Limits.from_json(limits), journal=entries)
    return {**outcome.to_json(), "progress": progress}


class SkillRunnerService:
    """Request handling without the HTTP transport, so tests can call it."""

    def __init__(self, token: str, runner_factory: Callable[[], SkillRunner],
                 jobs: int = 2, *, cgroups: CgroupManager | None = None,
                 require_cgroup: bool = False, seccomp: bool = False) -> None:
        if len(token) < TOKEN_MIN_LENGTH:
            raise ValueError(
                f"The service token needs at least {TOKEN_MIN_LENGTH} characters")
        self._token = token.encode("utf-8")
        self._runner_factory = runner_factory
        self._jobs = threading.BoundedSemaphore(jobs)
        self._cgroups = cgroups
        self._require_cgroup = require_cgroup
        self._seccomp = seccomp

    def cgroup_ready(self) -> bool:
        return self._cgroups is not None and self._cgroups.ensure()

    def health(self) -> dict[str, Any]:
        return {"status": "ok", "runtime": RUNTIME,
                "python": sys.version.split()[0],
                "cgroup": self.cgroup_ready(), "seccomp": self._seccomp}

    def authorized(self, header: str | None) -> bool:
        prefix = "Bearer "
        if not header or not header.startswith(prefix):
            return False
        return hmac.compare_digest(header[len(prefix):].encode("utf-8"),
                                   self._token)

    def handle(self, method: str, path: str,
               body: bytes) -> tuple[HTTPStatus, dict[str, Any]]:
        if method == "GET" and path == "/v1/health":
            return HTTPStatus.OK, self.health()
        if method != "POST" or path not in ("/v1/check", "/v1/test",
                                            "/v1/run"):
            return HTTPStatus.NOT_FOUND, {"error": "not_found"}
        try:
            request = json.loads(body, parse_constant=_reject_constant)
        except (ValueError, RecursionError):
            return HTTPStatus.BAD_REQUEST, {"error": "invalid_json"}
        if not isinstance(request, dict):
            return HTTPStatus.BAD_REQUEST, {"error": "invalid_request"}
        if path != "/v1/check" and self._require_cgroup \
                and not self.cgroup_ready():
            return HTTPStatus.SERVICE_UNAVAILABLE, {
                "error": "cgroup_unavailable"}
        if not self._jobs.acquire(blocking=False):
            return HTTPStatus.SERVICE_UNAVAILABLE, {"error": "busy"}
        try:
            with tempfile.TemporaryDirectory(prefix="naim-skill-job-") as root:
                chain = write_chain(request.get("chain"), Path(root))
                if path == "/v1/check":
                    return HTTPStatus.OK, check_chain(chain, request)
                runner = self._runner_factory()
                if path == "/v1/run":
                    return HTTPStatus.OK, run_call(runner, chain, request)
                limits = Limits.from_json(request.get("limits") or {})
                report = runner.run_tests(chain, limits)
                return HTTPStatus.OK, report.to_json()
        except (RequestError, ValueError, TypeError) as error:
            return HTTPStatus.BAD_REQUEST, {"error": "invalid_request",
                                            "message": str(error)[:500]}
        finally:
            self._jobs.release()


def _handler(service: SkillRunnerService) -> type[BaseHTTPRequestHandler]:
    class Handler(BaseHTTPRequestHandler):
        server_version = "naim-skill-runner"
        sys_version = ""

        def _reply(self, status: HTTPStatus, payload: dict[str, Any]) -> None:
            data = json.dumps(payload, ensure_ascii=False).encode("utf-8")
            self.send_response(status)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def _serve(self, method: str) -> None:
            if (method, self.path) == ("GET", "/v1/health"):
                self._reply(HTTPStatus.OK, service.health())
                return
            if not service.authorized(self.headers.get("Authorization")):
                self._reply(HTTPStatus.UNAUTHORIZED, {"error": "unauthorized"})
                return
            try:
                length = int(self.headers.get("Content-Length") or 0)
            except ValueError:
                length = -1
            if length < 0 or length > BODY_LIMIT:
                self._reply(HTTPStatus.REQUEST_ENTITY_TOO_LARGE,
                            {"error": "body_limit"})
                return
            body = self.rfile.read(length) if length else b""
            self._reply(*service.handle(method, self.path, body))

        def do_GET(self) -> None:  # noqa: N802 - name from BaseHTTPRequestHandler
            self._serve("GET")

        def do_POST(self) -> None:  # noqa: N802
            self._serve("POST")

        def log_message(self, format: str, *args: Any) -> None:
            sys.stderr.write(f"{self.address_string()} {format % args}\n")

    return Handler


def _log(message: str) -> None:
    sys.stderr.write(f"naim-skill-runner: {message}\n")


def _cgroup_manager(root: Path) -> CgroupManager | None:
    """Mount the cgroup2 root when the service owns a cgroup namespace."""
    if not root.is_dir():
        return None
    try:
        mount_cgroup2(root)
    except OSError as error:
        _log(f"call cgroups are not available: {error}")
        return None
    if not is_cgroup2(root):
        return None
    manager = CgroupManager(root)
    if not manager.ensure():
        _log("the cgroup is not delegated yet; the service tries again later")
    return manager


def _seccomp_filter(required: bool) -> bytes | None:
    try:
        return build_filter()
    except (OSError, subprocess.SubprocessError) as error:
        if required:
            raise RuntimeError("the seccomp filter of skill programs is "
                               "not available") from error
        _log(f"the seccomp filter is not available: {error}")
        return None


def serve(host: str, port: int) -> None:
    token = os.environ.get("NAIM_SKILL_RUNNER_TOKEN", "")
    jobs = int(os.environ.get("NAIM_SKILL_RUNNER_JOBS", "2"))
    # A plane sets this variable. It also makes the seccomp filter required.
    require = os.environ.get("NAIM_SKILL_RUNNER_REQUIRE_CGROUP") == "1"
    cgroups = _cgroup_manager(DEFAULT_ROOT)
    seccomp_filter = _seccomp_filter(require)
    # One warm sandbox for each job slot: a call runs again after each
    # operation of the controller, and the next run takes a warm sandbox.
    BubblewrapLauncher.remove_stale_folders()
    launcher = BubblewrapLauncher(seccomp_filter=seccomp_filter,
                                  cgroups=cgroups, warm=jobs)
    service = SkillRunnerService(token, lambda: SkillRunner(launcher), jobs,
                                 cgroups=cgroups, require_cgroup=require,
                                 seccomp=seccomp_filter is not None)
    launcher.refill_later()
    server = ThreadingHTTPServer((host, port), _handler(service))
    server.daemon_threads = True
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
    try:
        run_server(server, READY_FILE)
    finally:
        launcher.close()


def run_server(server: ThreadingHTTPServer, ready_file: Path) -> None:
    """Serve until shutdown. The ready file exists while the socket listens."""
    ready_file.write_text("ready\n", encoding="ascii")
    try:
        server.serve_forever()
    finally:
        ready_file.unlink(missing_ok=True)
        server.server_close()

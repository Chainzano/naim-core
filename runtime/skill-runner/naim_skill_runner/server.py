"""HTTP service of the skill executor.

SkillsFactory sends a skill chain with its package files and gets the result
of the static checks or of the package tests. The service keeps no state: it
writes the packages to a private temporary folder for one request.

    POST /v1/check   {"chain": [package, ...], "inputSchema"?, "outputSchema"?}
    POST /v1/test    {"chain": [package, ...], "limits": {...}}
    GET  /v1/health

A package is {"skillId", "version", "entrypoint", "effects",
"files": [{"path", "contentBase64"}]}. The chain lists the versions from the
root skill to the checked skill. Every request needs the bearer token from
NAIM_SKILL_RUNNER_TOKEN.
"""

from __future__ import annotations

import base64
import binascii
import hmac
import json
import os
import re
import sys
import tempfile
import threading
from collections.abc import Callable
from http import HTTPStatus
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

from jsonschema import Draft202012Validator
from jsonschema.exceptions import SchemaError

from .checks import PACKAGE_LIMIT, check_package
from .runner import Limits, SkillPackage, SkillRunner
from .sandbox import BubblewrapLauncher

RUNTIME = {"python": "3.13", "libraries": "naim-skill-libs-2026.11"}
BODY_LIMIT = 8 * 1024 * 1024
MAX_FILES = 200
PATH_PART = re.compile(r"^[A-Za-z0-9_.-]{1,100}$")
TOKEN_MIN_LENGTH = 32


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
        files = item.get("files")
        if (not isinstance(skill_id, str) or not isinstance(version, int)
                or isinstance(version, bool) or not isinstance(entrypoint, str)
                or not isinstance(effects, list)
                or not all(isinstance(effect, str) for effect in effects)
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
        packages.append(SkillPackage(skill_id, version, entrypoint,
                                     frozenset(effects), directory))
    return packages


def check_chain(chain: list[SkillPackage],
                schemas: dict[str, Any]) -> dict[str, Any]:
    leaf = chain[-1]
    ancestors = tuple(package.skill_id for package in reversed(chain[:-1]))
    problems = [problem.to_json() for problem in
                check_package(leaf.directory, leaf.skill_id, leaf.entrypoint,
                              ancestors)]
    for name in ("inputSchema", "outputSchema"):
        if name not in schemas:
            continue
        try:
            Draft202012Validator.check_schema(schemas[name])
        except SchemaError as error:
            problems.append({"check": "schemas", "path": name, "line": 0,
                             "message": error.message[:500]})
    return {"passed": not problems, "problems": problems}


class SkillRunnerService:
    """Request handling without the HTTP transport, so tests can call it."""

    def __init__(self, token: str, runner_factory: Callable[[], SkillRunner],
                 jobs: int = 2) -> None:
        if len(token) < TOKEN_MIN_LENGTH:
            raise ValueError(
                f"The service token needs at least {TOKEN_MIN_LENGTH} characters")
        self._token = token.encode("utf-8")
        self._runner_factory = runner_factory
        self._jobs = threading.BoundedSemaphore(jobs)

    def authorized(self, header: str | None) -> bool:
        prefix = "Bearer "
        if not header or not header.startswith(prefix):
            return False
        return hmac.compare_digest(header[len(prefix):].encode("utf-8"),
                                   self._token)

    def handle(self, method: str, path: str,
               body: bytes) -> tuple[HTTPStatus, dict[str, Any]]:
        if method == "GET" and path == "/v1/health":
            return HTTPStatus.OK, {"status": "ok", "runtime": RUNTIME,
                                   "python": sys.version.split()[0]}
        if method != "POST" or path not in ("/v1/check", "/v1/test"):
            return HTTPStatus.NOT_FOUND, {"error": "not_found"}
        try:
            request = json.loads(body, parse_constant=_reject_constant)
        except (ValueError, RecursionError):
            return HTTPStatus.BAD_REQUEST, {"error": "invalid_json"}
        if not isinstance(request, dict):
            return HTTPStatus.BAD_REQUEST, {"error": "invalid_request"}
        if not self._jobs.acquire(blocking=False):
            return HTTPStatus.SERVICE_UNAVAILABLE, {"error": "busy"}
        try:
            with tempfile.TemporaryDirectory(prefix="naim-skill-job-") as root:
                chain = write_chain(request.get("chain"), Path(root))
                if path == "/v1/check":
                    return HTTPStatus.OK, check_chain(chain, request)
                limits = Limits.from_json(request.get("limits") or {})
                report = self._runner_factory().run_tests(chain, limits)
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


def serve(host: str, port: int) -> None:
    token = os.environ.get("NAIM_SKILL_RUNNER_TOKEN", "")
    jobs = int(os.environ.get("NAIM_SKILL_RUNNER_JOBS", "2"))
    service = SkillRunnerService(token, lambda: SkillRunner(BubblewrapLauncher()),
                                 jobs)
    server = ThreadingHTTPServer((host, port), _handler(service))
    server.daemon_threads = True
    server.serve_forever()

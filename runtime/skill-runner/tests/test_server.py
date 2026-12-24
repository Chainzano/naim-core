"""Tests of the HTTP service of the skill executor."""

from __future__ import annotations

import base64
import json
import tempfile
import threading
import time
import unittest
from pathlib import Path
import urllib.error
import urllib.request
from http import HTTPStatus
from http.server import ThreadingHTTPServer
from unittest.mock import patch

from naim_skill_runner import SkillPackage, SkillRunner
from naim_skill_runner.checks import PACKAGE_LIMIT
from naim_skill_runner.cgroups import CgroupManager
from naim_skill_runner.server import SkillRunnerService, _handler, run_server

from .fixtures import PackageTestCase, launcher, single_skill

TOKEN = "synthetic-skill-runner-token-0123456789"


def request_package(package: SkillPackage) -> dict:
    files = [{"path": path.relative_to(package.directory).as_posix(),
              "contentBase64": base64.b64encode(path.read_bytes()).decode()}
             for path in sorted(package.directory.rglob("*")) if path.is_file()]
    return {"skillId": package.skill_id, "version": package.version,
            "entrypoint": package.entrypoint,
            "effects": sorted(package.effects),
            "ctxGroups": sorted(package.ctx_groups), "files": files}


class ServiceTests(PackageTestCase):
    def setUp(self) -> None:
        super().setUp()
        self.service = SkillRunnerService(TOKEN, lambda: SkillRunner(launcher()))

    def call(self, path: str, request: dict) -> tuple[HTTPStatus, dict]:
        return self.service.handle("POST", path,
                                   json.dumps(request).encode("utf-8"))

    def test_check_and_test_the_design_example(self):
        chain = [request_package(package) for package in self.csv_chain()]
        status, check = self.call("/v1/check", {"chain": chain})
        self.assertEqual((status, check), (HTTPStatus.OK,
                                           {"passed": True, "problems": []}))
        status, report = self.call("/v1/test", {"chain": chain})
        self.assertEqual(status, HTTPStatus.OK)
        self.assertTrue(report["passed"], report)
        self.assertEqual(report["total"], 2)

    def test_check_problems(self):
        package = request_package(self.package("probe", {
            "skill.py": "import os\n"}, entrypoint="skill:Probe"))
        status, check = self.call("/v1/check", {"chain": [package]})
        self.assertEqual(status, HTTPStatus.OK)
        self.assertFalse(check["passed"])
        self.assertIn("imports", {problem["check"]
                                  for problem in check["problems"]})

    def test_schema_check(self):
        chain = [request_package(package) for package in self.csv_chain()]
        status, check = self.call("/v1/check", {
            "chain": chain, "inputSchema": {"type": "object"},
            "outputSchema": {"type": "object", "required": "total"}})
        self.assertEqual(status, HTTPStatus.OK)
        self.assertEqual([problem["check"] for problem in check["problems"]],
                         ["schemas"])
        self.assertEqual(check["problems"][0]["path"], "outputSchema")

    def test_schema_check_reports_timeout(self):
        chain = [request_package(package) for package in self.csv_chain()]
        schema = {"type": "object"}
        with patch("naim_skill_runner.server.validate",
                   side_effect=TimeoutError) as validate:
            status, check = self.call("/v1/check", {
                "chain": chain, "inputSchema": schema})

        self.assertEqual(status, HTTPStatus.OK)
        self.assertEqual(check, {"passed": False, "problems": [{
            "check": "schemas", "path": "inputSchema", "line": 0,
            "message": "Schema validation timed out"}]})
        validate.assert_called_once()
        self.assertEqual(validate.call_args.args, (schema,))
        self.assertIn("deadline", validate.call_args.kwargs)

    def test_unsafe_file_paths(self):
        for path in ("../skill.py", "/etc/passwd", "a//b.py", "tests/./x.py",
                     "a\\b.py", ""):
            with self.subTest(path=path):
                package = {"skillId": "probe", "version": 1,
                           "entrypoint": "skill:Probe", "effects": ["none"],
                           "ctxGroups": [], "files": [{"path": path, "contentBase64": ""}]}
                status, reply = self.call("/v1/check", {"chain": [package]})
                self.assertEqual(status, HTTPStatus.BAD_REQUEST, reply)

    def test_package_limit(self):
        data = base64.b64encode(b"0" * (PACKAGE_LIMIT + 1)).decode()
        package = {"skillId": "probe", "version": 1,
                   "entrypoint": "skill:Probe", "effects": ["none"],
                   "ctxGroups": [], "files": [{"path": "data.bin", "contentBase64": data}]}
        status, reply = self.call("/v1/check", {"chain": [package]})
        self.assertEqual(status, HTTPStatus.BAD_REQUEST)
        self.assertIn("too large", reply["message"])

    def test_invalid_requests(self):
        self.assertEqual(self.service.handle("POST", "/v1/check", b"NaN")[0],
                         HTTPStatus.BAD_REQUEST)
        self.assertEqual(self.call("/v1/check", {"chain": []})[0],
                         HTTPStatus.BAD_REQUEST)
        self.assertEqual(self.call("/v1/start", {})[0], HTTPStatus.NOT_FOUND)

    def test_busy(self):
        service = SkillRunnerService(TOKEN, lambda: SkillRunner(launcher()),
                                     jobs=1)
        service._jobs.acquire()
        status, reply = service.handle(
            "POST", "/v1/check", json.dumps({"chain": []}).encode())
        self.assertEqual((status, reply), (HTTPStatus.SERVICE_UNAVAILABLE,
                                           {"error": "busy"}))

    def run_request(self, body: str, **fields) -> dict:
        package = request_package(self.package("probe", {
            "skill.py": single_skill("probe", body, effects=("read",))},
            effects=("read",)))
        return {"chain": [package], "arguments": {},
                "inputSchema": {"type": "object"},
                "outputSchema": {"type": "object"}, **fields}

    def test_run_completes_with_progress(self):
        status, reply = self.call("/v1/run", self.run_request(
            'ctx.progress("count", 40)\n'
            'return {"now": ctx.now().isoformat()}'))
        self.assertEqual(status, HTTPStatus.OK, reply)
        self.assertEqual(reply["status"], "completed", reply)
        self.assertEqual(reply["result"]["status"], "ok")
        self.assertEqual(reply["progress"], [{"stage": "count", "percent": 40}])
        self.assertEqual([entry["op"] for entry in reply["journal"]],
                         ["clock.now"])

    def test_run_suspends_without_backends_and_resumes(self):
        body = ('ctx.progress("search", 10)\n'
                'hits = ctx.knowledge.search("vpn", 3)\n'
                'ctx.progress("done", 100)\n'
                'return {"hits": hits}')
        status, reply = self.call("/v1/run", self.run_request(body))
        self.assertEqual((status, reply["status"]),
                         (HTTPStatus.OK, "suspended"), reply)
        self.assertEqual(reply["pending"], {
            "seq": 0, "op": "knowledge.search",
            "args": {"query": "vpn", "limit": 3}, "effect": "read",
            "group": "knowledge"})
        self.assertEqual(reply["progress"], [{"stage": "search", "percent": 10}])
        entry = {"seq": 0, "op": "knowledge.search",
                 "args": {"query": "vpn", "limit": 3}, "ok": True,
                 "value": [{"id": "b1"}], "error": "",
                 "receipt": {"op": "knowledge.search", "status": "ok"}}
        status, reply = self.call("/v1/run",
                                  self.run_request(body, journal=[entry]))
        self.assertEqual(reply["status"], "completed", reply)
        self.assertEqual(reply["result"]["data"], {"hits": [{"id": "b1"}]})
        self.assertEqual(reply["result"]["evidence"],
                         [{"op": "knowledge.search", "status": "ok"}])
        # The replayed stage is not sent again.
        self.assertEqual(reply["progress"], [{"stage": "done", "percent": 100}])

    def test_run_invalid_requests(self):
        request = self.run_request('return {}')
        for name, value in (("inputSchema", None), ("outputSchema", []),
                            ("arguments", []), ("journal", [{"seq": 0}]),
                            ("journal", {}), ("limits", {"memory_mb": 0})):
            with self.subTest(name=name, value=value):
                status, reply = self.call("/v1/run", {**request, name: value})
                self.assertEqual(status, HTTPStatus.BAD_REQUEST, reply)
        status, reply = self.call("/v1/run", {**request, "arguments": {"a": 1},
                                              "inputSchema": {"type": "object",
                                                              "maxProperties": 0}})
        self.assertEqual((status, reply["status"]), (HTTPStatus.OK, "failed"))
        self.assertTrue(reply["error"].startswith("invalid_arguments"))

    def test_cgroup_is_required_in_a_plane(self):
        root = Path(tempfile.mkdtemp(prefix="naim-cgroup-missing-"))
        self.addCleanup(root.rmdir)
        service = SkillRunnerService(TOKEN, lambda: SkillRunner(launcher()),
                                     cgroups=CgroupManager(root / "missing"),
                                     require_cgroup=True, seccomp=True)
        request = json.dumps(self.run_request('return {}')).encode()
        for path in ("/v1/run", "/v1/test"):
            self.assertEqual(service.handle("POST", path, request),
                             (HTTPStatus.SERVICE_UNAVAILABLE,
                              {"error": "cgroup_unavailable"}))
        self.assertEqual(service.handle("POST", "/v1/check", request)[0],
                         HTTPStatus.OK)
        health = service.handle("GET", "/v1/health", b"")[1]
        self.assertEqual((health["cgroup"], health["seccomp"]), (False, True))

    def test_short_token_is_refused(self):
        with self.assertRaises(ValueError):
            SkillRunnerService("short", lambda: SkillRunner(launcher()))


class TransportTests(PackageTestCase):
    def setUp(self) -> None:
        super().setUp()
        service = SkillRunnerService(TOKEN, lambda: SkillRunner(launcher()))
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), _handler(service))
        thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        thread.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(self.server.shutdown)
        self.url = f"http://127.0.0.1:{self.server.server_address[1]}"

    def fetch(self, path: str, token: str | None,
              body: dict | None = None) -> tuple[int, dict]:
        headers = {"Content-Type": "application/json"}
        if token:
            headers["Authorization"] = f"Bearer {token}"
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(self.url + path, data=data,
                                         headers=headers)
        try:
            with urllib.request.urlopen(request, timeout=30) as reply:
                return reply.status, json.loads(reply.read())
        except urllib.error.HTTPError as error:
            return error.code, json.loads(error.read())

    def test_health_needs_no_token(self):
        status, health = self.fetch("/v1/health", None)
        self.assertEqual(status, 200)
        self.assertEqual(health["runtime"]["libraries"],
                         "naim-skill-libs-2026.11")
        self.assertEqual((health["cgroup"], health["seccomp"]), (False, False))

    def test_token_is_required(self):
        chain = [request_package(package) for package in self.csv_chain()]
        for path in ("/v1/check", "/v1/test", "/v1/run"):
            self.assertEqual(self.fetch(path, None, {"chain": chain})[0], 401)
            self.assertEqual(
                self.fetch(path, TOKEN + "x", {"chain": chain})[0], 401)

    def test_check_over_http(self):
        chain = [request_package(package) for package in self.csv_chain()]
        status, check = self.fetch("/v1/check", TOKEN, {"chain": chain})
        self.assertEqual((status, check["passed"]), (200, True))


class ReadyFileTests(unittest.TestCase):
    def test_ready_file_exists_while_the_service_listens(self):
        folder = tempfile.TemporaryDirectory(prefix="naim-ready-test-")
        self.addCleanup(folder.cleanup)
        ready = Path(folder.name) / "naim-ready"
        service = SkillRunnerService(TOKEN, lambda: SkillRunner(launcher()))
        server = ThreadingHTTPServer(("127.0.0.1", 0), _handler(service))
        thread = threading.Thread(target=run_server, args=(server, ready))
        thread.start()
        deadline = time.monotonic() + 10
        while not ready.exists() and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertTrue(ready.exists())
        server.shutdown()
        thread.join(timeout=10)
        self.assertFalse(ready.exists())


if __name__ == "__main__":
    unittest.main()

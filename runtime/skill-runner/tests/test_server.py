"""Tests of the HTTP service of the skill executor."""

from __future__ import annotations

import base64
import json
import threading
import unittest
import urllib.error
import urllib.request
from http import HTTPStatus
from http.server import ThreadingHTTPServer

from naim_skill_runner import SkillPackage, SkillRunner
from naim_skill_runner.checks import PACKAGE_LIMIT
from naim_skill_runner.server import SkillRunnerService, _handler

from .fixtures import PackageTestCase, launcher

TOKEN = "synthetic-skill-runner-token-0123456789"


def request_package(package: SkillPackage) -> dict:
    files = [{"path": path.relative_to(package.directory).as_posix(),
              "contentBase64": base64.b64encode(path.read_bytes()).decode()}
             for path in sorted(package.directory.rglob("*")) if path.is_file()]
    return {"skillId": package.skill_id, "version": package.version,
            "entrypoint": package.entrypoint,
            "effects": sorted(package.effects), "files": files}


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

    def test_unsafe_file_paths(self):
        for path in ("../skill.py", "/etc/passwd", "a//b.py", "tests/./x.py",
                     "a\\b.py", ""):
            with self.subTest(path=path):
                package = {"skillId": "probe", "version": 1,
                           "entrypoint": "skill:Probe", "effects": ["none"],
                           "files": [{"path": path, "contentBase64": ""}]}
                status, reply = self.call("/v1/check", {"chain": [package]})
                self.assertEqual(status, HTTPStatus.BAD_REQUEST, reply)

    def test_package_limit(self):
        data = base64.b64encode(b"0" * (PACKAGE_LIMIT + 1)).decode()
        package = {"skillId": "probe", "version": 1,
                   "entrypoint": "skill:Probe", "effects": ["none"],
                   "files": [{"path": "data.bin", "contentBase64": data}]}
        status, reply = self.call("/v1/check", {"chain": [package]})
        self.assertEqual(status, HTTPStatus.BAD_REQUEST)
        self.assertIn("too large", reply["message"])

    def test_invalid_requests(self):
        self.assertEqual(self.service.handle("POST", "/v1/check", b"NaN")[0],
                         HTTPStatus.BAD_REQUEST)
        self.assertEqual(self.call("/v1/check", {"chain": []})[0],
                         HTTPStatus.BAD_REQUEST)
        self.assertEqual(self.call("/v1/run", {})[0], HTTPStatus.NOT_FOUND)

    def test_busy(self):
        service = SkillRunnerService(TOKEN, lambda: SkillRunner(launcher()),
                                     jobs=1)
        service._jobs.acquire()
        status, reply = service.handle(
            "POST", "/v1/check", json.dumps({"chain": []}).encode())
        self.assertEqual((status, reply), (HTTPStatus.SERVICE_UNAVAILABLE,
                                           {"error": "busy"}))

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

    def test_token_is_required(self):
        self.assertEqual(self.fetch("/v1/health", None)[0], 401)
        self.assertEqual(self.fetch("/v1/health", TOKEN + "x")[0], 401)
        status, health = self.fetch("/v1/health", TOKEN)
        self.assertEqual(status, 200)
        self.assertEqual(health["runtime"]["libraries"],
                         "naim-skill-libs-2026.11")

    def test_check_over_http(self):
        chain = [request_package(package) for package in self.csv_chain()]
        status, check = self.fetch("/v1/check", TOKEN, {"chain": chain})
        self.assertEqual((status, check["passed"]), (200, True))


if __name__ == "__main__":
    unittest.main()

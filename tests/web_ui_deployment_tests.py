"""Start runtime/web-ui/docker-compose.yml with the real images and a controller stub."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
import urllib.error
import urllib.request
import uuid

REPO = Path(__file__).resolve().parents[1]
COMPOSE = REPO / "runtime/web-ui/docker-compose.yml"
# The stub accepts each key. Production containers on this host keep their names.
OVERRIDE = """
services:
  naim-web-ui:
    container_name: !reset null
  controller:
    image: ${NAIM_WEB_UI_IMAGE}
    command: ["caddy", "respond", "--access-log", "--listen", ":18080", "--header",
              "Content-Type: application/json", '{"stub":true}']
"""


class Deployment(unittest.TestCase):
    web_ui_image = ""
    project = ""

    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory(prefix="naim-web-ui-deployment-")
        cls.addClassCleanup(directory.cleanup)
        override = Path(directory.name) / "override.yml"
        override.write_text(OVERRIDE, encoding="utf-8")
        cls.files = ["-f", str(COMPOSE), "-f", str(override)]
        cls.environment = {
            **os.environ, "NAIM_WEB_UI_IMAGE": cls.web_ui_image,
            "NAIM_CONTROLLER_UPSTREAM": "http://controller:18080",
            "NAIM_WEB_UI_LISTEN": "127.0.0.1:",
            "NAIM_WEB_UI_NETWORK": cls.project,
        }
        cls.addClassCleanup(cls.compose, "down", "--volumes")
        cls.compose("up", "--detach")
        cls.web_ui = "http://" + cls.compose("port", "naim-web-ui", "8080")
        for url in (cls.web_ui + "/health", cls.web_ui + "/api/v1/ready"):
            cls.wait(url)

    @classmethod
    def compose(cls, *arguments):
        return subprocess.run(
            ["docker", "compose", "--project-name", cls.project, *cls.files, *arguments],
            env=cls.environment, check=True, stdout=subprocess.PIPE, text=True).stdout.strip()

    @classmethod
    def wait(cls, url):
        for _ in range(60):
            try:
                with urllib.request.urlopen(url, timeout=1):
                    return
            except OSError:
                time.sleep(.5)
        print(cls.compose("logs", "--no-color"), file=sys.stderr)
        raise RuntimeError(f"{url} did not become ready")

    def request(self, url, body=None, headers=None):
        data = None if body is None else json.dumps(body).encode()
        request = urllib.request.Request(url, data=data, headers={
            "Content-Type": "application/json",
            "Accept": "application/json, text/event-stream", **(headers or {})})
        try:
            response = urllib.request.urlopen(request, timeout=10)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            return response.status, response.read().decode()

    def test_web_ui_sends_api_requests_to_the_controller(self):
        self.assertEqual(self.request(self.web_ui + "/api/v1/planes"), (200, '{"stub":true}'))

    def test_the_web_ui_sends_mcp_requests_to_the_controller(self):
        # The controller checks the host that the client used.
        status, body = self.request(self.web_ui + "/mcp", {}, {"Host": "naim.example"})
        self.assertEqual((status, body), (200, '{"stub":true}'))
        # Caddy writes the line after the answer: JSON, because there is no terminal.
        for _ in range(20):
            log = self.compose("logs", "--no-color", "controller")
            if '"host":"naim.example"' in log:
                break
            time.sleep(.5)
        self.assertIn('"host":"naim.example"', log)

    def test_the_defaults_run_next_to_a_controller_on_the_host(self):
        environment = {key: value for key, value in os.environ.items() if not key.startswith("NAIM_")}
        config = json.loads(subprocess.check_output(
            ["docker", "compose", "-f", str(COMPOSE), "config", "--format", "json"], env=environment))
        ports = {name: [(port.get("host_ip"), port["published"]) for port in service["ports"]]
                 for name, service in config["services"].items()}
        self.assertEqual(ports, {"naim-web-ui": [(None, "18081")]})
        for service in config["services"].values():
            self.assertEqual(service["environment"]["NAIM_CONTROLLER_UPSTREAM"],
                             "http://host.docker.internal:18080")
            # No client of the published port is a proxy.
            self.assertEqual(service["environment"]["NAIM_WEB_UI_TRUSTED_PROXIES"], "127.0.0.1/32")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--web-ui-image", required=True)
    parser.add_argument("--project-name", default="naim-web-ui-test-" + uuid.uuid4().hex[:12])
    args = parser.parse_args()
    Deployment.web_ui_image = args.web_ui_image
    Deployment.project = args.project_name
    result = unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(Deployment))
    raise SystemExit(0 if result.wasSuccessful() else 1)

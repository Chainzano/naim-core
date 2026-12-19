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
  naim-mcp:
    container_name: !reset null
  controller:
    image: ${NAIM_WEB_UI_IMAGE}
    command: ["caddy", "respond", "--listen", ":18080", "--header",
              "Content-Type: application/json", '{"stub":true}']
"""
INITIALIZE = {"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {
    "protocolVersion": "2025-06-18", "capabilities": {},
    "clientInfo": {"name": "deployment-test", "version": "1"}}}


class Deployment(unittest.TestCase):
    web_ui_image = ""
    mcp_image = ""
    project = ""

    @classmethod
    def setUpClass(cls):
        directory = tempfile.TemporaryDirectory(prefix="naim-web-ui-deployment-")
        cls.addClassCleanup(directory.cleanup)
        override = Path(directory.name) / "override.yml"
        override.write_text(OVERRIDE, encoding="utf-8")
        cls.files = ["-f", str(COMPOSE), "-f", str(override)]
        cls.environment = {
            **os.environ, "NAIM_WEB_UI_IMAGE": cls.web_ui_image, "NAIM_MCP_IMAGE": cls.mcp_image,
            "NAIM_CONTROLLER_UPSTREAM": "http://controller:18080",
            "NAIM_WEB_UI_LISTEN": "127.0.0.1:", "NAIM_MCP_LISTEN": "127.0.0.1:",
            "NAIM_MCP_ALLOWED_HOSTS": "naim.example,127.0.0.1",
            "NAIM_WEB_UI_NETWORK": cls.project,
        }
        cls.addClassCleanup(cls.compose, "down", "--volumes")
        cls.compose("up", "--detach")
        cls.web_ui = "http://" + cls.compose("port", "naim-web-ui", "8080")
        cls.mcp = "http://" + cls.compose("port", "naim-mcp", "18085")
        for url in (cls.web_ui + "/health", cls.mcp + "/health", cls.web_ui + "/api/v1/ready"):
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

    def test_clients_reach_the_mcp_adapter_through_the_web_ui(self):
        self.assertEqual(self.request(self.web_ui + "/mcp", INITIALIZE)[0], 401)
        status, body = self.request(self.web_ui + "/mcp", INITIALIZE, {
            "Authorization": "Bearer naim_key_test", "Host": "naim.example"})
        self.assertEqual(status, 200, body)
        self.assertEqual(json.loads(body)["result"]["serverInfo"]["name"], "naim")

    def test_the_mcp_adapter_refuses_an_unknown_host(self):
        status, body = self.request(self.mcp + "/mcp", INITIALIZE, {"Host": "other.example"})
        self.assertEqual((status, json.loads(body)["code"]), (403, "host_forbidden"))

    def test_the_mcp_adapter_has_no_write_access_and_no_capabilities(self):
        container = self.compose("ps", "--quiet", "naim-mcp")
        settings = json.loads(subprocess.check_output(["docker", "inspect", container]))[0]["HostConfig"]
        self.assertTrue(settings["ReadonlyRootfs"])
        self.assertEqual(settings["CapDrop"], ["ALL"])

    def test_the_defaults_run_next_to_a_controller_on_the_host(self):
        environment = {key: value for key, value in os.environ.items() if not key.startswith("NAIM_")}
        config = json.loads(subprocess.check_output(
            ["docker", "compose", "-f", str(COMPOSE), "config", "--format", "json"], env=environment))
        ports = {name: [(port.get("host_ip"), port["published"]) for port in service["ports"]]
                 for name, service in config["services"].items()}
        self.assertEqual(ports, {"naim-web-ui": [(None, "18081")], "naim-mcp": [("127.0.0.1", "18085")]})
        for service in config["services"].values():
            self.assertEqual(service["environment"]["NAIM_CONTROLLER_UPSTREAM"],
                             "http://host.docker.internal:18080")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--web-ui-image", required=True)
    parser.add_argument("--mcp-image", required=True)
    parser.add_argument("--project-name", default="naim-web-ui-test-" + uuid.uuid4().hex[:12])
    args = parser.parse_args()
    Deployment.web_ui_image = args.web_ui_image
    Deployment.mcp_image = args.mcp_image
    Deployment.project = args.project_name
    result = unittest.TextTestRunner(verbosity=2).run(
        unittest.defaultTestLoader.loadTestsFromTestCase(Deployment))
    raise SystemExit(0 if result.wasSuccessful() else 1)

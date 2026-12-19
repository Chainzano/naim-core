"""Check the real static server at a release boundary, without API credentials."""
import argparse
from contextlib import contextmanager
from pathlib import Path
import subprocess
import tempfile
import time
import unittest
import urllib.error
import urllib.request
import uuid


# Takes the place of the controller: it answers with the headers that tell it who
# the client is, and ends the connection of each other request.
UPSTREAM = """{
  admin off
  auto_https off
}
:9000 {
  @echo path /api/echo /api/v1/events/stream /mcp
  route {
    respond @echo "{header.X-Forwarded-For}|{header.X-Forwarded-Proto}|{header.X-Forwarded-Host}"
    abort
  }
}
"""


def docker(*arguments):
    return subprocess.check_output(["docker", *arguments], text=True).strip()


@contextmanager
def server(image, name):
    config = Path(__file__).resolve().parents[1] / "runtime/web-ui/Caddyfile"
    with tempfile.TemporaryDirectory(prefix="naim-ui-static-") as directory:
        upstream = Path(directory) / "upstream.Caddyfile"
        upstream.write_text(UPSTREAM)
        root = Path(directory) / "srv"
        root.mkdir()
        (root / "assets").mkdir()
        (root / "index.html").write_text("<!doctype html><title>Release entry</title>")
        (root / "assets/current.js").write_text("console.log('current release');")
        started = False
        try:
            docker("run", "--detach", "--name", name,
                   "--publish", "127.0.0.1::8080", "--volume", f"{root}:/srv:ro",
                   "--volume", f"{config}:/etc/caddy/Caddyfile:ro",
                   "--volume", f"{upstream}:/etc/caddy/upstream.Caddyfile:ro",
                   "--env", "NAIM_CONTROLLER_UPSTREAM=127.0.0.1:9000", image)
            started = True
            docker("exec", "--detach", name, "caddy", "run", "--adapter", "caddyfile",
                   "--config", "/etc/caddy/upstream.Caddyfile")
            endpoint = "http://" + docker("port", name, "8080/tcp")
            for _ in range(40):
                try:
                    with urllib.request.urlopen(endpoint + "/health", timeout=1), \
                            urllib.request.urlopen(endpoint + "/api/echo", timeout=1):
                        break
                except (OSError, urllib.error.URLError):
                    time.sleep(.1)
            else:
                raise RuntimeError("Static server did not become ready")
            yield endpoint
        finally:
            if started:
                subprocess.run(["docker", "rm", "--force", name], check=True,
                               stdout=subprocess.DEVNULL)


class StaticDelivery(unittest.TestCase):
    endpoint = ""

    def request(self, path, headers=None):
        request = urllib.request.Request(self.endpoint + path, headers=headers or {})
        try:
            response = urllib.request.urlopen(request, timeout=3)
        except urllib.error.HTTPError as error:
            response = error
        with response:
            return response.status, response.headers, response.read().decode()

    def test_entry_and_client_routes_require_revalidation(self):
        for path in ["/", "/index.html", "/models/training"]:
            with self.subTest(path=path):
                status, headers, body = self.request(path)
                self.assertEqual(status, 200)
                self.assertIn("Release entry", body)
                self.assertEqual(headers.get("Cache-Control"), "no-cache")
        _, headers, _ = self.request("/")
        status, headers, _ = self.request("/", {"If-None-Match": headers["ETag"]})
        self.assertEqual(status, 304)
        self.assertEqual(headers.get("Cache-Control"), "no-cache")

    def test_current_script_has_script_content(self):
        status, headers, body = self.request("/assets/current.js")
        self.assertEqual(status, 200)
        self.assertIn("javascript", headers.get("Content-Type", ""))
        self.assertIn("current release", body)

    def test_removed_script_does_not_receive_the_html_entry(self):
        status, _, body = self.request("/assets/previous-release.js")
        self.assertEqual(status, 404)
        self.assertNotIn("Release entry", body)

    def test_health_and_api_do_not_use_the_client_fallback(self):
        self.assertEqual(self.request("/health")[0:3:2], (200, "ok"))
        status, _, body = self.request("/api/unavailable")
        self.assertEqual(status, 502)
        self.assertNotIn("Release entry", body)

    def test_controller_gets_the_client_address_of_the_last_proxy(self):
        # This test is the proxy before the Web UI: it adds the last entry. A client
        # can send the entries before it. A private address is one more proxy.
        for path in ["/api/echo", "/api/v1/events/stream", "/mcp"]:
            for entries in ["198.51.100.7", "203.0.113.9, 198.51.100.7",
                            "203.0.113.9, 198.51.100.7, 10.0.0.3"]:
                with self.subTest(path=path, entries=entries):
                    status, _, body = self.request(path, {
                        "Host": "naim.example", "X-Forwarded-For": entries,
                        "X-Forwarded-Proto": "https"})
                    self.assertEqual((status, body), (200, "198.51.100.7|https|naim.example"))

    def test_controller_gets_one_address_without_a_proxy(self):
        _, _, body = self.request("/api/echo")
        address = body.split("|")[0]
        self.assertTrue(address)
        self.assertNotIn(",", address)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", default="caddy:2.10.2-alpine")
    parser.add_argument("--container-name", default="naim-ui-static-" + uuid.uuid4().hex)
    args = parser.parse_args()
    with server(args.image, args.container_name) as endpoint:
        StaticDelivery.endpoint = endpoint
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(StaticDelivery)
        result = unittest.TextTestRunner(verbosity=2).run(suite)
    raise SystemExit(0 if result.wasSuccessful() else 1)

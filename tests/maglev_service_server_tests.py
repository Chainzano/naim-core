import importlib.util
import json
import os
import pathlib
import socket
import threading
import time
import unittest
from unittest import mock


REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
SERVER_PATH = REPO_ROOT / "runtime" / "maglev-service" / "server.py"


def load_server(environment=None):
    spec = importlib.util.spec_from_file_location(
        "maglev_service_server_under_test", SERVER_PATH
    )
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    with mock.patch.dict(os.environ, environment or {}, clear=True):
        spec.loader.exec_module(module)
    return module


class MaglevServiceServerTests(unittest.TestCase):
    def test_prune_limits_active_nodes(self):
        module = load_server({"MAGLEV_SERVICE_MAX_DISCOVERY_NODES": "2"})
        items = [
            {"deviceId": "one"},
            {"deviceId": "two"},
            {"deviceId": "three"},
        ]

        self.assertEqual(
            [item["deviceId"] for item in module.prune_advertisements(items)],
            ["two", "three"],
        )

    def test_advertisement_size_uses_compact_utf8_json(self):
        module = load_server()
        advertisement = {"deviceId": "node", "label": "узел"}

        self.assertEqual(
            module.advertisement_size(advertisement),
            len(
                json.dumps(
                    advertisement, separators=(",", ":"), sort_keys=True
                ).encode("utf-8")
            ),
        )

    def test_server_configuration_has_bounded_defaults(self):
        module = load_server()

        self.assertEqual(module.MAX_CONNECTIONS, 64)
        self.assertEqual(module.REQUEST_TIMEOUT_SECONDS, 15)
        self.assertEqual(module.MAX_DISCOVERY_NODES, 1024)
        self.assertEqual(module.MAX_ADVERTISEMENT_BYTES, 64 * 1024)

    def test_office_chat_interval_comes_from_the_plane(self):
        module = load_server()
        cases = {
            "": None,
            "0": 0,
            "600": 600,
            "86400": 86400,
            "86401": None,
            "-1": None,
            "five": None,
        }
        for value, expected in cases.items():
            with self.subTest(value=value), mock.patch.dict(
                os.environ,
                {"MAGLEV_SERVICE_OFFICE_CHAT_INTERVAL_SECONDS": value},
                clear=True,
            ):
                self.assertEqual(
                    module.discovery_payload()["office"]["chatIntervalSeconds"],
                    expected,
                )

    def test_server_rejects_connection_above_limit(self):
        module = load_server(
            {
                "MAGLEV_SERVICE_MAX_CONNECTIONS": "2",
                "MAGLEV_SERVICE_REQUEST_TIMEOUT_SECONDS": "5",
            }
        )
        server = module.BoundedThreadingHTTPServer(
            ("127.0.0.1", 0), module.Handler
        )
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        first = socket.create_connection(server.server_address)
        second = socket.create_connection(server.server_address)
        first.sendall(b"G")
        second.sendall(b"G")
        time.sleep(0.05)
        third = socket.create_connection(server.server_address)
        third.settimeout(1)
        response = third.recv(256)
        first.close()
        second.close()
        third.close()
        server.shutdown()
        server.server_close()
        thread.join(timeout=1)

        self.assertIn(b"503 Service Unavailable", response)


if __name__ == "__main__":
    unittest.main()

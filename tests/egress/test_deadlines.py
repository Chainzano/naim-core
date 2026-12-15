"""Absolute transport and admission deadlines, using only local canaries."""

import json
import os
from pathlib import Path
import socket
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "runtime/egress"))
from policy import Denied
from server import Server
from transport import PublicReader


class SlowHandler(BaseHTTPRequestHandler):
    def do_GET(self):
        try:
            if self.path == "/headers":
                for value in b"HTTP/1.1 200 OK\r\nContent-Length: 100\r\n\r\n":
                    self.connection.sendall(bytes([value]))
                    time.sleep(0.03)
            else:
                self.send_response(200)
                self.send_header("Content-Length", "100" if self.path == "/body" else "2")
                self.end_headers()
                if self.path == "/body":
                    for _ in range(100):
                        self.wfile.write(b"x")
                        self.wfile.flush()
                        time.sleep(0.03)
                else:
                    self.wfile.write(b"ok")
        except OSError:
            pass

    def log_message(self, *_):
        pass


class DeadlineTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), SlowHandler)
        self.thread = threading.Thread(target=lambda: self.server.serve_forever(poll_interval=0.01), daemon=True)
        self.thread.start()
        self.pid_path = Path(self.temp.name) / "child.pid"
        # Test-only worker redirects an approved public address to our local
        # socket. Production has no resolver/command supplied by an API caller.
        worker = Path(self.temp.name) / "fixture.py"
        worker.write_text('''import json, os, socket, sys, time
from pathlib import Path
sys.path.insert(0, %r)
from transport import PinnedReader
Path(%r, 'ready-%%d' %% os.getpid()).touch()
gate=int(os.environ['NAIM_READER_GATE_FD'])
assert os.read(gate,1)==b'1'
os.close(gate)
Path(%r).write_text(str(os.getpid()))
request = json.load(sys.stdin)
def resolve(host, port, **kwargs):
    if request['url'].endswith('/dns'):
        time.sleep(10)
    return [(socket.AF_INET, socket.SOCK_STREAM, 6, '', ('93.184.216.34', port))]
class CanarySocket(socket.socket):
    def connect(self, address):
        assert address == ('93.184.216.34', 80)
        return super().connect(%r)
d = PinnedReader(resolver=resolve, connect=CanarySocket).get(request['url'])
sys.stdout.buffer.write(json.dumps({'url':d.url, 'content_type':d.content_type, 'size':len(d.body)}).encode()+b'\\n'+d.body)
''' % (str(ROOT / "runtime/egress"), self.temp.name, str(self.pid_path), self.server.server_address))
        self.worker_command = [sys.executable, "-I", str(worker)]
        self.reader = self.make_reader()

    def make_reader(self):
        return PublicReader(timeout=0.35, _worker_command=self.worker_command)

    def ready_pids(self):
        return sorted(int(path.name[6:]) for path in Path(self.temp.name).glob("ready-*"))

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()
        self.temp.cleanup()

    def assert_deadline(self, path):
        started = time.monotonic()
        with self.assertRaisesRegex(Denied, "outbound_deadline"):
            self.reader.get("http://example.com/" + path)
        elapsed = time.monotonic() - started
        self.assertLess(elapsed, 1.5)
        self.assertGreater(elapsed, 0.25)
        pid = int(self.pid_path.read_text())
        # wait() in the parent must reap the child, not leave a resolver or
        # slow-response process alive after the request slot is released.
        with self.assertRaises(ProcessLookupError):
            os.kill(pid, 0)

    def test_blocked_dns_is_terminated_and_reaped(self):
        self.assert_deadline("dns")

    def test_slow_drip_headers_do_not_extend_deadline(self):
        self.assert_deadline("headers")

    def test_slow_drip_body_does_not_extend_deadline(self):
        self.assert_deadline("body")

    def test_allowed_local_canary_completes_through_child(self):
        self.assertEqual(self.reader.get("http://example.com/ok").body, b"ok")
        with self.assertRaises(ProcessLookupError):
            os.kill(int(self.pid_path.read_text()), 0)

    def test_default_worker_has_fixed_entrypoint_and_fail_closed_errors(self):
        reader = PublicReader(timeout=1)
        # A literal IP is rejected before launching any network operation.
        with self.assertRaises(Denied):
            reader.get("http://127.0.0.1/")
        self.assertIn("transport_worker.py", reader._worker_command[-1])
        self.assertIn("-I", reader._worker_command)


class WarmDeadlineTests(DeadlineTests):
    """The deadline tests again, each read in a worker that started before it."""

    def make_reader(self):
        reader = PublicReader(timeout=0.35, warm=1, _worker_command=self.worker_command)
        self.addCleanup(reader.close)
        reader.prestart()
        self.assertEqual(reader.idle(), 1)
        return reader

    def wait_ready(self, count):
        deadline = time.monotonic() + 5
        while len(self.ready_pids()) < count and time.monotonic() < deadline:
            time.sleep(0.01)
        return self.ready_pids()

    def test_warm_worker_waits_at_its_gate_and_serves_one_read(self):
        [warm] = self.wait_ready(1)
        # Before the read the worker did no work after its gate.
        self.assertFalse(self.pid_path.exists())
        self.assertEqual(self.reader.get("http://example.com/ok").body, b"ok")
        self.assertEqual(int(self.pid_path.read_text()), warm)
        with self.assertRaises(ProcessLookupError):
            os.kill(warm, 0)
        # The next read has a new worker.
        self.assertEqual(len(self.wait_ready(2)), 2)
        self.assertEqual(self.reader.idle(), 1)

    def test_failed_stop_registration_ends_the_worker_before_its_gate(self):
        [warm] = self.wait_ready(1)

        def refuse(process):
            raise RuntimeError("release_cancelled")

        with self.assertRaisesRegex(RuntimeError, "release_cancelled"):
            self.reader.get("http://example.com/ok", control=refuse)
        with self.assertRaises(ProcessLookupError):
            os.kill(warm, 0)
        # The worker did no work after its gate.
        self.assertFalse(self.pid_path.exists())

    def test_close_stops_the_waiting_worker_before_its_gate(self):
        [warm] = self.wait_ready(1)
        self.reader.close()
        self.assertEqual(self.reader.idle(), 0)
        with self.assertRaises(ProcessLookupError):
            os.kill(warm, 0)
        self.assertFalse(self.pid_path.exists())
        self.reader.prestart()
        self.assertEqual(self.reader.idle(), 0)
        # A closed reader still reads, with a worker of its own.
        self.assertEqual(self.reader.get("http://example.com/ok").body, b"ok")


class IncomingDeadlineTests(unittest.TestCase):
    def test_slow_incoming_header_releases_admission_slot(self):
        server = Server(("127.0.0.1", 0), object())
        server.request_timeout = 0.25
        thread = threading.Thread(target=lambda: server.serve_forever(poll_interval=0.01), daemon=True)
        thread.start()
        connection = socket.create_connection(server.server_address)
        connection.settimeout(1)
        try:
            started = time.monotonic()
            for byte in b"POST /v1/execute HTTP/1.1\r\n":
                try:
                    connection.sendall(bytes([byte]))
                except OSError:
                    break
                time.sleep(0.03)
            self.assertLess(time.monotonic() - started, 1)
            try:
                self.assertEqual(connection.recv(4096), b"")
            except ConnectionResetError:
                pass
            # No request reaches Broker; no admitted slot remains occupied.
            deadline = time.monotonic() + 1
            while server.slots._value != 16 and time.monotonic() < deadline:
                time.sleep(0.01)
            self.assertEqual(server.slots._value, 16)
        finally:
            connection.close()
            server.shutdown()
            server.server_close()
            thread.join()


if __name__ == "__main__":
    unittest.main()

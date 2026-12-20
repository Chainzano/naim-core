"""Use real HTTP connections and synthetic work to verify scoped cancellation."""
import json
import http.client
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request


with socket.socket() as selected:
    selected.bind(("127.0.0.1", 0))
    port = selected.getsockname()[1]
base = f"http://127.0.0.1:{port}"


def get(path):
    with urllib.request.urlopen(base + path, timeout=2) as response:
        return json.load(response)


def wait(predicate):
    deadline = time.monotonic() + 5
    while time.monotonic() < deadline:
        try:
            if predicate(get("/status")):
                return
        except (OSError, ValueError):
            pass
        time.sleep(0.01)
    raise AssertionError("The native dispatch handshake did not complete")


def request(plane="synthetic", hold=False):
    connection = socket.create_connection(("127.0.0.1", port), timeout=3)
    headers = "x-test-hold: 1\r\n" if hold else ""
    connection.sendall((f"POST /api/v1/planes/{plane}/interaction/chat/completions HTTP/1.1\r\n"
                        f"Host: 127.0.0.1\r\nContent-Length: 2\r\n{headers}\r\n{{}}").encode())
    return connection


def finish(connection):
    response = http.client.HTTPResponse(connection)
    response.begin()
    assert response.status == 200
    response.read()
    connection.close()


# The probe server gives the plane "synthetic" a dispatch queue; other planes
# have none.
environment = dict(os.environ)
with tempfile.TemporaryDirectory(prefix="naim-dispatch-http-") as root:
    with (Path(root) / "server.log").open("wb") as log:
        # setpriv: a test that is killed leaves no server.
        process = subprocess.Popen(["setpriv", "--pdeathsig", "KILL", sys.argv[1], base,
                                    "dispatch-server"],
                                   env=environment, stdout=log, stderr=log)
        held = queued = other = None
        try:
            wait(lambda state: state["starts"] == 0)
            held = request(hold=True)
            wait(lambda state: state["starts"] == 1)
            queued = request()
            wait(lambda state: state["pending"] == 1)
            queued.close()
            queued = None
            wait(lambda state: state["pending"] == 0 and state["cancelled"] == 1)
            assert get("/status")["starts"] == 1, "Disconnected work started a generation"
            get("/release")
            finish(held)
            held = None
            wait(lambda state: state["completed"] == 1)
            live = request()
            finish(live)
            other = request("off-plane", hold=True)
            wait(lambda state: state["starts"] == 3)
            other.close()
            other = None
            get("/release")
            wait(lambda state: state["completed"] == 3)
            assert get("/status")["cancelled"] == 1, "Cancellation changed an off plane"
            print("PASS JSON dispatch disconnect removal, permit reuse and off-plane isolation")
        finally:
            for connection in (held, queued, other):
                if connection is not None:
                    connection.close()
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait(timeout=3)

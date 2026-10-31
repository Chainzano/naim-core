"""Private service entry, duplicate start, crash recovery and peer identity."""
import json
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import time


def receive(connection, size):
    result = b""
    while len(result) < size:
        chunk = connection.recv(size - len(result))
        if not chunk:
            raise ConnectionError("The service closed its channel")
        result += chunk
    return result


with tempfile.TemporaryDirectory(prefix="naim-owner-cli-") as temporary:
    root = Path(temporary).resolve()
    for name in ("config", "rpc", "runtime", "state", "bindings", "source"):
        (root / name).mkdir(mode=0o700)
    path = root / "config/owner.json"
    endpoint = root / "rpc/owner"
    config = {
        "version": 1, "endpoint": str(endpoint), "headUid": os.geteuid(),
        "privateState": str(root / "state"), "runtimeRoot": str(root / "runtime"),
        "bindingsDirectory": str(root / "bindings"),
        "serviceExecutable": "/missing/native-owner", "sandboxLauncher": "/missing/bwrap",
        "activeTasksPerSource": 8, "sourceOwners": 4,
        "sources": [{"headRoot": "/client/project", "ownerRoot": str(root / "source")}],
        "publicRuntime": [], "protectedPaths": [],
    }
    path.write_text(json.dumps(config), encoding="utf-8")
    path.chmod(0o600)

    def call():
        with socket.socket(socket.AF_UNIX) as connection:
            connection.settimeout(2)
            connection.connect(str(endpoint))
            request = {
                "bindingId": "naim-workspace-owner-v1", "requestId": "entry-check",
                "operation": "scope_bind", "argument": {
                    "principal": "alice", "sourceRoot": "/client/project",
                    "argument": {}, "bindingId": "", "approved": False, "timeoutMs": 1000,
                },
            }
            body = json.dumps(request).encode("utf-8")
            connection.sendall(struct.pack("!I", len(body)) + body)
            size, = struct.unpack("!I", receive(connection, 4))
            assert size < 1024 * 1024
            response = json.loads(receive(connection, size))
            assert response["requestId"] == "entry-check"
            assert response["result"]["status"] == "unavailable", response

    def start():
        process = subprocess.Popen([sys.argv[1], str(path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        until = time.monotonic() + 5
        while True:
            assert process.poll() is None, process.communicate()
            try:
                call()
                return process
            except (OSError, ConnectionError):
                if time.monotonic() >= until:
                    process.kill()
                    raise AssertionError("The workspace owner did not start")
                time.sleep(0.02)

    first = start()
    try:
        duplicate = subprocess.run([sys.argv[1], str(path)], capture_output=True, timeout=3)
        assert duplicate.returncode == 1 and b"endpoint lease" in duplicate.stderr, duplicate
        call()
        first.kill()
        first.communicate(timeout=3)
        assert endpoint.is_socket(), "The killed process did not leave a recovery case"
        first = start()
        call()
        first.terminate()
        first.communicate(timeout=3)
        assert first.returncode == 0 and not endpoint.exists()
        path.chmod(0o644)
        refused = subprocess.run([sys.argv[1], str(path)], capture_output=True, timeout=3)
        assert refused.returncode == 1 and b"private owner file" in refused.stderr, refused
        path.chmod(0o600)
        config["headUid"] = os.geteuid() + 1
        path.write_text(json.dumps(config), encoding="utf-8")
        first = subprocess.Popen([sys.argv[1], str(path)], stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        until = time.monotonic() + 5
        while not endpoint.exists():
            assert first.poll() is None, first.communicate()
            assert time.monotonic() < until, "The peer-identity fixture did not start"
            time.sleep(0.02)
        try:
            call()
        except (OSError, ConnectionError):
            pass
        else:
            raise AssertionError("An untrusted peer entered the service")
    finally:
        if first.poll() is None:
            first.terminate()
        first.communicate(timeout=3)
print("Workspace owner CLI: duplicate start, crash recovery, private config and peer identity PASS")

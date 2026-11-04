"""Actual controller and hostd route controls with a root-controlled synthetic key."""
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import json
import os
import subprocess
import sys
import tempfile
import threading

if (not hasattr(os, "geteuid") or os.geteuid() != 0 or
        os.environ.get("NAIM_BOUNDARY_PRIVATE_MOUNT_NS") != "1" or
        os.readlink("/proc/self/ns/mnt") == os.readlink("/proc/1/ns/mnt")):
    print("Requires the isolated Linux root fixture for operator-file authority")
    raise SystemExit(77)
token = "synthetic-service-route-" + "8" * 40
captures = []
class Peer(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass
    def do_POST(self):
        payload = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        captures.append({"path": self.path, "valid": self.headers.get("Authorization") == "Bearer " + token,
                         "pcm": payload.get("pcmBase64") == "AP8BgA=="})
        valid = captures[-1]["valid"] and self.path == "/v1/audio/alignment"
        body = b'{"status":"ready","cues":[{"phoneme":"a"}]}'
        self.send_response(200 if valid else 403)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)
peer = ThreadingHTTPServer(("127.0.0.1", 0), Peer)
thread = threading.Thread(target=peer.serve_forever, daemon=True)
thread.start()
mounted = False
try:
    with tempfile.TemporaryDirectory(prefix="voice-route-", dir="/run") as root:
        etc = Path(root) / "etc"
        key = etc / "naim/voice-maker/synthetic/active/token"
        key.parent.mkdir(parents=True)
        key.write_text(token)
        key.chmod(0o600)
        # This program requires an already-private mount namespace. No host
        # directory or real key is changed. Exit closes the private mount.
        subprocess.run(["/usr/bin/mount", "--bind", str(etc), "/etc"], check=True)
        mounted = True
        env = {**os.environ, "NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE": str(key)}
        for mode in ("controller-alignment", "hostd-alignment"):
            result = subprocess.run([sys.argv[1], "http://127.0.0.1:" + str(peer.server_port), mode],
                                    env=env, capture_output=True, text=True, timeout=10)
            assert result.returncode == 0 and json.loads(result.stdout)["status"] == 200, mode
        denied = subprocess.run([sys.argv[1], "http://127.0.0.1:" + str(peer.server_port), "hostd-alignment-other"],
                                env=env, capture_output=True, timeout=10)
        assert denied.returncode == 1, "Alignment policy admitted an unknown subpath"
        for mode in ("controller-alignment-foreign", "hostd-alignment-foreign"):
            denied = subprocess.run([sys.argv[1], "http://127.0.0.1:" + str(peer.server_port), mode],
                                    env=env, capture_output=True, timeout=10)
            assert denied.returncode == 1, "A foreign plane reused the process-global key"
        assert len(captures) == 2 and all(value["valid"] and value["pcm"] for value in captures)
        subprocess.run(["/usr/bin/umount", "/etc"], check=True)
        mounted = False
        print(json.dumps({"controls": 5, "passed": True, "models": 0}))
finally:
    if mounted:
        subprocess.run(["/usr/bin/umount", "/etc"], check=False)
    peer.shutdown()
    peer.server_close()
    thread.join(timeout=2)
    assert not thread.is_alive()

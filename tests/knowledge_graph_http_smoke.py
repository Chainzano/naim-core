"""Exercise the real Knowledge HTTP server with an isolated, temporary store."""
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request


def main(binary):
    if os.geteuid() != 0:
        raise RuntimeError("Run as root: runtime token files require root-owned parent directories")
    with tempfile.TemporaryDirectory(prefix="naim-graph-http-", dir="/run") as directory:
        root = Path(directory)
        token = secrets.token_hex(32)
        (root / "token").write_text(token)
        (root / "token").chmod(0o600)
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            port = listener.getsockname()[1]
        env = dict(os.environ, NAIM_KNOWLEDGE_STORE_PATH=str(root / "store"),
                   NAIM_KNOWLEDGE_STATUS_PATH=str(root / "status.json"),
                   NAIM_READY_FILE=str(root / "ready"),
                   NAIM_KNOWLEDGE_SERVICE_TOKEN_FILE=str(root / "token"),
                   NAIM_KNOWLEDGE_PORT=str(port), NAIM_KNOWLEDGE_LISTEN_HOST="127.0.0.1")
        with (root / "server.log").open("w") as log:
            process = subprocess.Popen([binary], env=env, stdout=log, stderr=log)
            try:
                def call(path, data=None, authenticated=True):
                    headers = {"Content-Type": "application/json"}
                    if authenticated:
                        headers["x-naim-knowledge-service-token"] = token
                    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}",
                        data=None if data is None else json.dumps(data).encode(), headers=headers)
                    with urllib.request.urlopen(request, timeout=10) as response:
                        return json.load(response)
                for _ in range(100):
                    try:
                        call("/health")
                        break
                    except (OSError, urllib.error.URLError):
                        if process.poll() is not None:
                            raise RuntimeError("Knowledge server stopped during startup: " + (root / "server.log").read_text())
                        time.sleep(0.1)
                else:
                    raise RuntimeError("Knowledge server did not start")
                for identity, scope in [("center", "team"), ("neighbor", "team"), ("hidden", "external_subject:other")]:
                    call("/v1/blocks", {"block_id": identity, "knowledge_id": identity, "plane_id": "graph-test",
                        "title": identity, "body": "Test evidence", "scope_ids": [scope], "payload": {"tags": ["test"]}})
                for identity, target in [("visible-link", "neighbor"), ("hidden-link", "hidden")]:
                    call("/v1/relations", {"relation_id": identity, "from_block_id": "center", "to_block_id": target, "type": "depends_on"})
                graph = call("/v1/graph-neighborhood", {"center_id": "center", "depth": 1, "plane_id": "graph-test", "scope_ids": ["team"]})
                assert len(graph["nodes"]) == 2 and len(graph["edges"]) == 1, graph
                assert "hidden" not in json.dumps(graph)
                assert all("body" not in node for node in graph["nodes"])
                overview = call("/v1/graph-overview", {"plane_id": "graph-test", "scope_ids": ["team"], "max_nodes": 1})
                assert overview["partial"] and overview["next_cursor"]
                try:
                    call("/v1/graph-overview", {}, authenticated=False)
                    raise AssertionError("Unauthenticated graph read was accepted")
                except urllib.error.HTTPError as error:
                    assert error.code == 401
                print(json.dumps({"status": "passed", "nodes": len(graph["nodes"]), "edges": len(graph["edges"]),
                                  "scoped": True, "bounded": True, "runtime_auth": True}))
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    main(sys.argv[1])

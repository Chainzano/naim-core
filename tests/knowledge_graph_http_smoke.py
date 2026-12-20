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
            # setpriv: a test that is killed leaves no server.
            process = subprocess.Popen(["setpriv", "--pdeathsig", "KILL", binary], env=env,
                                       stdout=log, stderr=log)
            try:
                def call(path, data=None, authenticated=True, trace=None, method=None):
                    headers = {"Content-Type": "application/json"}
                    if authenticated:
                        headers["x-naim-knowledge-service-token"] = token
                    if trace is not None:
                        headers["x-naim-knowledge-retrieval-trace"] = json.dumps(trace)
                    request = urllib.request.Request(f"http://127.0.0.1:{port}{path}",
                        data=None if data is None else json.dumps(data).encode(), headers=headers,
                        method=method)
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
                call("/v1/blocks", {"block_id": "index-anchor", "knowledge_id": "index-anchor",
                    "plane_id": "graph-test", "title": "Index anchor", "body": "Declared navigation",
                    "scope_ids": ["team"], "payload": {"links": [
                        {"knowledge_id": "neighbor"}, {"knowledge_id": "hidden"}]}})
                index_graph = call("/v1/graph-neighborhood", {"center_id": "index-anchor", "depth": 1,
                    "plane_id": "graph-test", "scope_ids": ["team"]})
                assert len(index_graph["edges"]) == 1 and index_graph["edges"][0]["origin"] == "index_payload", index_graph
                assert index_graph["index_links"]["state"] == "ready" and "hidden" not in json.dumps(index_graph)
                route = call("/v1/query-route", {"query": "anchor", "plane_id": "graph-test", "scope_ids": ["team"]})
                assert route["shard_requests"], route
                status_before = call("/v1/status")["latest_event_sequence"]
                trace = {"origin": "model_retrieval", "request_id": "http-retrieval-test", "trace_id": "http-retrieval-test",
                         "span_id": "context", "plane_id": "graph-test", "scope_ids": ["team"]}
                query = {"query": "center", "plane_id": "graph-test", "scope_ids": ["team"]}
                call("/v1/context", dict(query, _retrieval_trace=trace))
                assert not call("/v1/graph-activity", query)["events"], "Public JSON cannot establish a model trace"
                context = call("/v1/context", query, trace=trace)
                assert "hidden" not in json.dumps(context), "Context relations must use the same endpoint visibility checks"
                context_events = call("/v1/graph-activity", query)["events"]
                assert any(event["type"] == "edge.traversed" for event in context_events), "Context must record its actual graph traversal"
                call("/v1/graph-neighborhood", dict(query, center_id="center", depth=1), trace=trace)
                call("/v1/graph-neighborhood", dict(query, center_id="index-anchor", depth=1), trace=trace)
                call("/v1/retrieval-context-included", {"block_ids": ["center"]}, trace=trace)
                events = call("/v1/graph-activity", query)["events"]
                assert any(event.get("relation_id", "").startswith("idx_") for event in events), "Model index traversal must reach the activity stream"
                types = {event["type"] for event in events}
                assert {"retrieval.started", "node.read", "edge.traversed", "context.included", "retrieval.completed"} <= types
                assert call("/v1/status")["latest_event_sequence"] == status_before
                assert not call("/v1/graph-activity", dict(query, scope_ids=["other"]))["events"]
                limit = {"plane_only": True, "plane_id": "other-plane"}
                link = dict(limit, relation_id="new-link", type="depends_on",
                            from_block_id="center", to_block_id="neighbor")
                closed = {"private_closed": True}
                secret = {"block_id": "private-note", "knowledge_id": "private-note",
                          "type": "subject_memory", "body": "Test evidence"}
                call("/v1/blocks", secret)
                status_before = call("/v1/status")["latest_event_sequence"]
                for path, data, method in [("/v1/blocks", dict(secret, **closed), "POST"),
                                           ("/v1/blocks/purge-batch",
                                            dict(closed, block_ids=["private-note"]), "POST"),
                                           ("/v1/heads/private-note",
                                            dict(closed, head_block_id="private-note"), "PUT"),
                                           ("/v1/blocks/center", limit, "DELETE"),
                                           ("/v1/relations/visible-link", limit, "DELETE"),
                                           ("/v1/relations", link, "POST")]:
                    try:
                        call(path, data, method=method)
                        raise AssertionError(f"A closed record changed: {method} {path}")
                    except urllib.error.HTTPError as error:
                        body = error.read().decode()
                        assert error.code == 403 and "write_refused" in body, (error.code, body)
                        assert "Test evidence" not in body, body
                assert call("/v1/status")["latest_event_sequence"] == status_before
                print(json.dumps({"status": "passed", "nodes": len(graph["nodes"]), "edges": len(graph["edges"]),
                                  "scoped": True, "bounded": True, "runtime_auth": True, "retrieval_events": len(events), "no_canonical_writes": True}))
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    main(sys.argv[1])

#!/usr/bin/env python3
"""Run real Controllers and the relay against a bounded local test runtime.

This checks the task protocol and HTTP adapters. It does not emulate GPU
execution or establish the quality of a model or a Training workflow.
"""

import argparse
import base64
import contextlib
import hashlib
import http.server
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import tempfile
import threading
import time
import urllib.error
import urllib.request


OPERATIONS = [
    "llm.generate", "training.run", "worker.run", "voice.transcribe",
    "voice.synthesize", "browsing.resolve", "skills.resolve", "app.execute", "knowledge.query",
]
ROOT = "/api/v1/delegation"


def port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def request(endpoint, path, method="GET", body=None, token=None, extra=None):
    headers = {"Content-Type": "application/json"}
    if token:
        headers["X-Naim-Session-Token"] = token
    headers.update(extra or {})
    encoded = None if body is None else json.dumps(body).encode()
    query = urllib.request.Request(endpoint + path, encoded, headers, method=method)
    try:
        with urllib.request.urlopen(query, timeout=10) as response:
            return response.status, json.load(response)
    except urllib.error.HTTPError as error:
        return error.code, json.load(error)


def expect(response, status):
    assert response[0] == status, (response, status)
    return response[1]


class Runtime(http.server.BaseHTTPRequestHandler):
    calls = []

    def log_message(self, *_):
        pass

    def do_GET(self):
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.end_headers()
        self.wfile.write(b'{"ready":true}')

    def do_POST(self):
        length = int(self.headers["Content-Length"])
        assert length <= 65536
        raw = self.rfile.read(length)
        if self.path == "/v1/transcribe/pcm":
            assert raw == bytes([1, 0, 2, 0])
            assert self.headers["Content-Type"].startswith("audio/pcm;")
            Runtime.calls.append(({"pcm": True}, dict(self.headers)))
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(b'{"text":"synthetic PCM result"}')
            return
        assert self.path == "/v1/execute"
        payload = json.loads(raw)
        Runtime.calls.append((payload, dict(self.headers)))
        if payload.get("text") == "disconnect-after-accept":
            self.connection.shutdown(socket.SHUT_RDWR)
            self.connection.close()
            return
        self.send_response(200)
        if payload.get("stream"):
            self.send_header("Content-Type", "text/event-stream")
            self.end_headers()
            for frame in [b'data: {"delta":"one"}\n\n',
                          b'data: {"delta":"two"}\n\n', b'data: [DONE]\n\n']:
                self.wfile.write(frame)
                self.wfile.flush()
                time.sleep(0.01)
        elif payload["operation"] == "voice.synthesize":
            self.send_header("Content-Type", "audio/octet-stream")
            self.end_headers()
            self.wfile.write(bytes([0, 255, 254, 13]))
        else:
            self.send_header("Content-Type", "application/json")
            self.end_headers()
            self.wfile.write(json.dumps({"value": payload["text"]}).encode())


def profile(operation, endpoint, slots):
    return {
        "operation": operation, "runtime": "test-rocm", "backend": "rocm",
        "platform": "linux/amd64", "model": "test-model", "slots": slots,
        "memory_bytes": 8192, "allowed_user_ids": [1], "endpoint": endpoint,
        "path": "/v1/execute", "driver": "http",
        "request_template": {"operation": operation},
        "input_schema": {
            "type": "object", "additionalProperties": False,
            "properties": {"text": {"type": "string", "maxLength": 200},
                           "stream": {"type": "boolean", "default": False}},
            "required": ["text"],
        },
        "input_bindings": {"text": "/text", "stream": "/stream"},
    }


def task(identifier, operation="llm.generate", stream=False):
    return {
        "id": identifier, "operation": operation,
        "requirements": {"backend": "rocm", "model": "test-model",
                         "platform": "linux/amd64", "memory_bytes": 4096},
        "input": {"text": "synthetic task input", "stream": stream},
        "deadline_ms": int(time.time() * 1000) + 30000,
    }


def wait_task(endpoint, token, identifier):
    deadline = time.monotonic() + 10
    cursor = 0
    events = []
    while time.monotonic() < deadline:
        state = expect(request(endpoint, ROOT + "/tasks/" + identifier +
                               "?after=" + str(cursor), token=token), 200)
        for event in state.get("events", []):
            assert event["sequence"] == cursor + 1, state
            cursor = event["sequence"]
            events.append(event["payload"])
        if state["phase"] not in ["running", "reserved", "dispatching", "uncertain"]:
            if not state.get("has_more_events", False):
                return state, events
        time.sleep(0.02)
    raise AssertionError("task did not complete within ten seconds")


def seed(database):
    with sqlite3.connect(database) as connection:
        connection.execute("INSERT INTO users(id,username,role) VALUES(1,'test-admin','admin')")
        connection.execute("INSERT INTO users(id,username,role) VALUES(2,'test-user','viewer')")
        for owner in [1, 2]:
            # The controller stores only the SHA-256 hash of a session token.
            token = "synthetic-session-" + str(owner)
            connection.execute(
                "INSERT INTO auth_sessions(token_hash,user_id,session_kind,expires_at) "
                "VALUES(?,?,'web','2099-01-01 00:00:00')",
                (hashlib.sha256(token.encode()).hexdigest(), owner),
            )


def run(controller, connector):
    controller, connector = Path(controller).resolve(), Path(connector).resolve()
    with tempfile.TemporaryDirectory(prefix="naim-task-http-") as temporary:
        work = Path(temporary)
        with contextlib.ExitStack() as cleanup:
            runtime = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Runtime)
            cleanup.callback(runtime.server_close)
            thread = threading.Thread(target=runtime.serve_forever, daemon=True)
            thread.start()
            cleanup.callback(runtime.shutdown)
            runtime_url = "http://127.0.0.1:" + str(runtime.server_port)
            processes = []

            def stop(process):
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait(timeout=5)

            nodes = []
            for name in ["a", "b"]:
                directory = work / name
                directory.mkdir()
                database = directory / "controller.sqlite"
                result = subprocess.run([str(controller), "init-db", "--db", str(database)],
                                        cwd=directory, capture_output=True, text=True, timeout=30)
                assert result.returncode == 0, result.stderr
                seed(database)
                listen = port()
                log = cleanup.enter_context((directory / "controller.log").open("w"))
                # setpriv: a test that is killed leaves no server.
                process = subprocess.Popen(
                    ["setpriv", "--pdeathsig", "KILL",
                     str(controller), "serve", "--db", str(database),
                     "--listen-host", "127.0.0.1", "--listen-port", str(listen)],
                    cwd=directory, stdout=log, stderr=log,
                    env={**os.environ, "NAIM_HOSTD_NODE_NAME": "test-" + name},
                )
                processes.append(process)
                cleanup.callback(stop, process)
                endpoint = "http://127.0.0.1:" + str(listen)
                for _ in range(100):
                    assert process.poll() is None, (directory / "controller.log").read_text()
                    try:
                        if request(endpoint, "/health")[0] == 200:
                            break
                    except OSError:
                        pass
                    time.sleep(0.05)
                else:
                    raise AssertionError("Controller did not start")
                nodes.append((endpoint, database))

            a, b = nodes[0][0], nodes[1][0]
            token = "synthetic-session-1"
            identity_a = expect(request(a, ROOT + "/identity", token=token), 200)
            identity_b = expect(request(b, ROOT + "/identity", token=token), 200)
            policy = {"send_operations": OPERATIONS, "receive_operations": OPERATIONS,
                      "max_concurrent": 2, "max_duration_ms": 60000}
            for origin, identity, destination in [(a, identity_b, b), (b, identity_a, a)]:
                expect(request(origin, ROOT + "/peers", "POST",
                               {"identity": identity, "endpoint": destination, "policy": policy}, token), 201)
            for endpoint, slots in [(a, 0), (b, 2)]:
                expect(request(endpoint, ROOT + "/executors", "PUT",
                               [profile(op, runtime_url, slots) for op in OPERATIONS], token), 200)

            expect(request(a, ROOT + "/identity"), 401)
            expect(request(a, ROOT + "/identity", extra={"X-Naim-Pair-Proxy": "1"}), 401)
            expect(request(a, ROOT + "/tasks", "POST", task("ungranted"),
                           "synthetic-session-2"), 403)
            expect(request(a, ROOT + "/peers", "POST", {}, token,
                           {"Origin": "https://untrusted.invalid"}), 403)

            for index, operation in enumerate(OPERATIONS):
                identifier = "direct-" + str(index)
                payload = task(identifier, operation)
                expect(request(a, ROOT + "/tasks", "POST", payload, token), 202)
                state, _ = wait_task(a, token, identifier)
                assert state["phase"] == "completed", state
                data = base64.b64decode(state["result"]["body_base64"])
                assert data == (bytes([0, 255, 254, 13]) if operation == "voice.synthesize"
                                else b'{"value": "synthetic task input"}'), data
                before = len(Runtime.calls)
                expect(request(a, ROOT + "/tasks", "POST", payload, token), 202)
                assert len(Runtime.calls) == before
                expect(request(a, ROOT + "/tasks/" + identifier,
                               token="synthetic-session-2"), 404)

            journal = expect(request(a, ROOT + "/tasks", token=token), 200)["tasks"]
            assert sorted(item["id"] for item in journal) == sorted(
                "direct-" + str(index) for index in range(len(OPERATIONS))), journal
            b_host = b.rsplit(":", 1)[1]
            for item in journal:
                assert item["phase"] == "completed", item
                assert item["operation"] in OPERATIONS, item
                assert item["delegated"] is True and item["cancelled"] is False, item
                assert item["peer"] == identity_b["fingerprint"], item
                assert item["peer_label"] == "127.0.0.1:" + b_host, item
            viewer_journal = expect(
                request(a, ROOT + "/tasks", token="synthetic-session-2"), 200)["tasks"]
            assert viewer_journal == [], viewer_journal

            payload = task("stream", stream=True)
            expect(request(a, ROOT + "/tasks", "POST", payload, token), 202)
            state, events = wait_task(a, token, "stream")
            assert state["phase"] == "completed", state
            stream = b"".join(base64.b64decode(e["data_base64"]) for e in events)
            assert stream == (b'data: {"delta":"one"}\n\n'
                              b'data: {"delta":"two"}\n\n'
                              b'data: [DONE]\n\n'), stream

            incompatible = task("incompatible")
            incompatible["requirements"]["backend"] = "cuda"
            start = time.monotonic()
            expect(request(a, ROOT + "/tasks", "POST", incompatible, token), 503)
            assert time.monotonic() - start < 3, "request entered a capacity wait queue"
            invalid = task("invalid-input")
            invalid["input"]["path"] = "/unapproved/path"
            expect(request(a, ROOT + "/tasks", "POST", invalid, token), 422)

            for endpoint, slots in [(a, 0), (b, 2)]:
                profiles = [profile(op, runtime_url, slots) for op in OPERATIONS]
                voice = next(item for item in profiles if item["operation"] == "voice.transcribe")
                voice.update({"request_format": "pcm-s16le", "path": "/v1/transcribe/pcm",
                              "request_template": {},
                              "input_schema": {"type": "object", "additionalProperties": False,
                                  "required": ["audio_base64"], "properties": {
                                      "audio_base64": {"type": "string", "maxLength": 128}}},
                              "input_bindings": {"audio_base64": "/audio_base64"}})
                expect(request(endpoint, ROOT + "/executors", "PUT", profiles, token), 200)
            pcm = task("pcm", "voice.transcribe")
            pcm["input"] = {"audio_base64": base64.b64encode(bytes([1, 0, 2, 0])).decode()}
            expect(request(a, ROOT + "/tasks", "POST", pcm, token), 202)
            state = wait_task(a, token, "pcm")[0]
            assert state["phase"] == "completed", state
            assert json.loads(base64.b64decode(state["result"]["body_base64"]))["text"] == "synthetic PCM result"

            unknown = task("unknown-outcome")
            unknown["input"]["text"] = "disconnect-after-accept"
            expect(request(a, ROOT + "/tasks", "POST", unknown, token), 202)
            assert wait_task(a, token, "unknown-outcome")[0]["phase"] == "interrupted"
            interrupted = expect(request(b, ROOT + "/interrupted", token=token), 200)["tasks"]
            assert len(interrupted) == 1, interrupted
            confirmation = dict(interrupted[0], stopped=True)
            expect(request(b, ROOT + "/confirm-stopped", "POST", confirmation,
                           "synthetic-session-2"), 403)
            expect(request(b, ROOT + "/confirm-stopped", "POST",
                           dict(confirmation, stopped=False), token), 422)
            expect(request(b, ROOT + "/confirm-stopped", "POST", confirmation, token), 200)
            assert wait_task(a, token, "unknown-outcome")[0]["phase"] == "failed"

            routes = [{"fingerprint": identity["fingerprint"],
                       "public_key_base64": identity["public_key_base64"], "endpoint": endpoint}
                      for identity, endpoint in [(identity_a, a), (identity_b, b)]]
            route_file = work / "routes.json"
            route_file.write_text(json.dumps(routes))
            relay_port = port()
            relay_log = cleanup.enter_context((work / "connector.log").open("w"))
            relay = subprocess.Popen(
                ["setpriv", "--pdeathsig", "KILL",
                 str(connector), "--listen-host", "127.0.0.1", "--listen-port", str(relay_port),
                 "--db", str(work / "connector.sqlite")], cwd=work,
                stdout=relay_log, stderr=relay_log,
                env={**os.environ, "NAIM_CONNECTOR_ROUTES_FILE": str(route_file)},
            )
            cleanup.callback(stop, relay)
            relay_url = "http://127.0.0.1:" + str(relay_port)
            for _ in range(100):
                assert relay.poll() is None, (work / "connector.log").read_text()
                try:
                    if request(relay_url, "/health")[0] == 200:
                        break
                except OSError:
                    pass
                time.sleep(0.05)
            else:
                raise AssertionError("Connector did not start")
            expect(request(a, ROOT + "/peers", "POST",
                           {"identity": identity_b, "endpoint": relay_url, "policy": policy}, token), 201)
            expect(request(relay_url, ROOT + "/exchange", "POST",
                           {"node_name": "test-a", "type": "status"}), 403)
            expect(request(a, ROOT + "/tasks", "POST", task("relayed"), token), 202)
            assert wait_task(a, token, "relayed")[0]["phase"] == "completed"
            for _, headers in Runtime.calls:
                assert not any(key.lower() in ["authorization", "cookie", "x-naim-session-token"]
                               for key in headers), headers
            for _, database in nodes:
                with sqlite3.connect(database) as connection:
                    assert connection.execute("SELECT COUNT(*) FROM planes").fetchone()[0] == 0
            print("Task HTTP integration: direct execution, 9 operations in 8 families, binary output and PCM input, "
                  "streaming, owner task journal, ownership, role checks, CSRF, schemas, reconciliation, relay and "
                  "no-plane-mutation passed")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--controller", required=True)
    parser.add_argument("--connector", required=True)
    options = parser.parse_args()
    run(options.controller, options.connector)

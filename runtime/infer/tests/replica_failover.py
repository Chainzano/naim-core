"""Exercise replica failover through a real inferctl loopback gateway."""

from collections import Counter
from contextlib import closing
from hashlib import sha256
import hmac
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import socket
import secrets
import struct
import subprocess
import sys
import tempfile
import threading
import time


HOST = "127.0.0.1"
CHAT_PATH = "/v1/chat/completions"
MODEL = "fixture-model"
STATUS_TIMEOUT = 15
HANG_TIMEOUT = 9


class ReplicaServer(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, name, ledger, port=0):
        self.name = name
        self.ledger = ledger
        self.pause_models = threading.Event()
        self.probe_arrived = threading.Event()
        self.release_probe = threading.Event()
        self.interrupted_streams = {marker: threading.Event() for marker in ("cut-a", "reset-a")}
        self.release_parallel = threading.Event()
        self.json_started = threading.Event()
        self.release_json = threading.Event()
        self.dispatch_probes = None
        self.dispatch_slots = 2
        self.terminal_written = threading.Event()
        self.release_terminal = threading.Event()
        super().__init__((HOST, port), ReplicaHandler)
        self.thread = threading.Thread(
            target=self.serve_forever, kwargs={"poll_interval": 0.02})
        self.thread.start()

    @property
    def url(self):
        return f"http://{HOST}:{self.server_port}"

    def stop(self):
        self.shutdown()
        self.server_close()
        self.release_probe.set()
        self.release_parallel.set()
        self.release_json.set()
        self.release_terminal.set()
        for release in self.interrupted_streams.values():
            release.set()
        self.thread.join()


class ReplicaHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def send_json(self, payload, status=200):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Connection", "close")
        self.end_headers()
        self.wfile.write(body)
        self.close_connection = True

    def do_GET(self):
        if self.path == "/health":
            self.send_json({"status": "ok"})
        elif self.path == "/v1/models":
            if self.server.pause_models.is_set():
                self.server.probe_arrived.set()
                self.server.release_probe.wait(30)
                self.close_connection = True
                return
            self.send_json({"data": [{"id": MODEL, "object": "model"}]})
        else:
            self.send_json({"error": "unknown fixture path"}, 404)

    def chunk(self, value):
        self.wfile.write(f"{len(value):x}\r\n".encode() + value + b"\r\n")
        self.wfile.flush()

    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path == "/internal/kv-match" and self.server.dispatch_probes is not None:
            self.server.dispatch_probes.append(self.server.name)
            self.send_json({"matched": len(data["hashes"]) if self.server.name == "B" else 0,
                            "busy": 0, "slots": self.server.dispatch_slots,
                            "available": self.server.dispatch_slots,
                            "interactive": True, "reserved": 0})
            return
        assert self.headers["X-Naim-Dispatch-Excluded"] is None
        marker = self.headers["X-Test-Id"]
        replica = self.server.name
        self.server.ledger.append((marker, replica))
        if self.path != CHAT_PATH:
            self.send_json({"error": "unknown fixture path"}, 404)
            return
        if not data["stream"]:
            if marker == "short-json":
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", "64")
                self.send_header("Connection", "close")
                self.end_headers()
                self.wfile.write(b'{"choices":')
                self.close_connection = True
                return
            if marker == "disconnect-json":
                self.server.json_started.set()
                if not self.server.release_json.wait(10):
                    self.close_connection = True
                    return
            # Successful requests commit their routing hints when the engine
            # confirms processing. Keep these samples below the rate threshold
            # so this test isolates availability and affinity.
            reply = {
                "replica": replica,
                "choices": [{"finish_reason": "stop"}],
                "timings": {"prompt_n": 12, "prompt_ms": 8, "cache_n": 0,
                            "predicted_n": 1, "predicted_ms": 10},
            }
            if "json_schema" in data.get("response_format", {}):
                schema = data["response_format"]["json_schema"]["schema"]
                reply["property_order"] = list(schema["properties"])
            self.send_json(reply)
            return
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Transfer-Encoding", "chunked")
        self.send_header("Connection", "close")
        self.end_headers()
        self.chunk(f'data: {{"replica":"{replica}","delta":"fixture"}}\n\n'.encode())
        release = self.server.interrupted_streams.get(marker)
        if release is not None:
            release.wait(30)
            if marker == "reset-a":
                # Linux linger with a zero timeout sends a TCP RST.
                self.connection.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER,
                                           struct.pack("ii", 1, 0))
                self.rfile.close()
                self.connection.close()
        else:
            if marker == "parallel-first":
                self.server.release_parallel.wait(30)
            if marker == "first-turn":
                self.chunk(b'data: {"timings":{"prompt_n":24,"prompt_ms":5}}\r\n\r\n'
                           b"data: [DO")
                self.chunk(b"NE]\r\n\r\n")
                self.server.terminal_written.set()
                if not self.server.release_terminal.wait(5):
                    self.close_connection = True
                    return
            elif marker == "bad-terminal":
                self.chunk(b"data: [DONE]\n")
            else:
                self.chunk(b'data: {"finish_reason":"stop"}\n\ndata: [DONE]\n\n')
            self.wfile.write(b"0\r\n\r\n")
            self.wfile.flush()
        self.close_connection = True


def reserve_ports():
    with socket.socket() as gateway, socket.socket() as api, socket.socket() as unused:
        for port in (gateway, api, unused):
            port.bind((HOST, 0))
        return tuple(port.getsockname()[1] for port in (gateway, api, unused))


def write_config(root, gateway, api, unused, urls):
    config = {
        "plane": {"name": "local-failover"},
        "control": {"root": str(root), "controller_url": f"http://{HOST}:{unused}"},
        "inference": {
            "runtime_engine": "llama.cpp", "distributed_backend": "none",
            "primary_infer_node": "fixture", "net_if": "lo", "api_port": api,
            "llama_port": unused, "models_root": str(root),
            "gguf_cache_dir": str(root), "infer_log_dir": str(root),
        },
        "gateway": {"listen_host": HOST, "listen_port": gateway, "server_name": "fixture"},
        "gpu_nodes": [],
        "worker_group": {"expected_workers": 0, "members": []},
        "replica_upstreams": urls,
    }
    for name, value in (
        ("config.json", config),
        ("profiles.json", {"profiles": {}}),
        ("active-model.json", {"model_id": MODEL, "served_model_name": MODEL}),
    ):
        (root / name).write_text(json.dumps(value), encoding="utf-8")


def wait_status(root, process, urls, available, timeout=STATUS_TIMEOUT):
    deadline = time.monotonic() + timeout
    count = sum(available)
    expected = {
        "runtime_phase": "running",
        "replica_groups_expected": len(urls),
        "replica_groups_ready": count,
        "replica_groups_degraded": len(urls) - count,
        "ready": count == len(urls),
        "launch_ready": count == len(urls),
        "replica_health_managed": True,
        "inference_ready": count > 0,
        "gateway_ready": True,
    }
    expected_upstreams = [url for url, ready in zip(urls, available) if ready]
    status = {}
    health = {}
    while time.monotonic() < deadline:
        assert process.poll() is None, f"inferctl exited with {process.returncode}"
        try:
            status = json.loads((root / "runtime-status.json").read_text(encoding="utf-8"))
            health = json.loads((root / "replica-health.json").read_text(encoding="utf-8"))
        except (FileNotFoundError, json.JSONDecodeError):
            time.sleep(0.05)
            continue
        if (all(status.get(key) == value for key, value in expected.items())
                and health.get("configured_upstreams") == list(urls)
                and health.get("ready_upstreams") == expected_upstreams
                and health.get("observed_replicas") == len(urls)
                and health.get("observed_at_unix_ms", 0) > 0):
            print(f"ready replicas {count}/{len(urls)}; confirmed {available}", flush=True)
            return
        time.sleep(0.05)
    observed = {key: status.get(key) for key in expected}
    raise AssertionError(f"status for {available}: expected {expected}, "
                         f"observed {observed}, replica health {health}")


def assert_cli_status(inferctl, root, ready):
    result = subprocess.run(
        [inferctl, "status", "--config", root / "config.json",
         "--profiles", root / "profiles.json"],
        cwd=root, check=True, capture_output=True, text=True, timeout=4)
    expected = {
        "replica_groups_expected=2",
        f"replica_groups_ready={ready}",
        f"replica_groups_degraded={2 - ready}",
        f"inference_ready={'yes' if ready else 'no'}",
        "gateway_ready=yes",
        f"launch_ready={'yes' if ready == 2 else 'no'}",
    }
    missing = expected.difference(result.stdout.splitlines())
    assert not missing, (missing, result.stdout)


def send_chat_request(connection, marker, prompt, stream):
    body = {"model": MODEL, "messages": [{"role": "user", "content": prompt}], "stream": stream}
    connection.request("POST", CHAT_PATH, json.dumps(body),
                       {"Content-Type": "application/json", "X-Test-Id": marker})


def chat(connection, marker, prompt, stream=False):
    send_chat_request(connection, marker, prompt, stream)
    return connection.getresponse()


def assert_interrupted_stream(gateway, marker, prompt, interrupt):
    connection = http.client.HTTPConnection(HOST, gateway, timeout=4)
    try:
        send_chat_request(connection, marker, prompt, stream=True)
        # Read the wire to see any second HTTP status after the first chunk.
        with connection.sock.makefile("rb") as wire:
            status = wire.readline()
            assert status.startswith(b"HTTP/1.1 200 "), (marker, status)
            for header in wire:
                if header == b"\r\n":
                    break
            else:
                raise AssertionError(f"{marker}: incomplete response headers")

            chunk_size = int(wire.readline(), 16)
            delta = wire.read(chunk_size)
            assert delta == b'data: {"replica":"A","delta":"fixture"}\n\n', (marker, delta)
            assert wire.read(2) == b"\r\n", marker
            interrupt()
            tail = wire.read()
            assert tail == b"", (marker, tail)
    finally:
        connection.close()


def assert_health(port, expected):
    connection = http.client.HTTPConnection(HOST, port, timeout=3)
    try:
        connection.request("GET", "/health")
        response = connection.getresponse()
        response.read()
        assert response.status == expected, (expected, response.status)
    finally:
        connection.close()


def assert_rejected(gateway, marker):
    connection = http.client.HTTPConnection(HOST, gateway, timeout=3)
    try:
        response = chat(connection, marker, "No ready replica")
        body = response.read()
        assert response.status == 503, (marker, response.status, body)
    finally:
        connection.close()


def check_transitions(inferctl, gateway, root, process, replicas, ledger):
    a, b = replicas
    urls = (a.url, b.url)
    # Restart A with the same address. The inferctl process stays in place.
    a_port = a.server_port
    forwarded = {}

    def send(marker, prompt, expected=None, stream=False):
        connection = http.client.HTTPConnection(HOST, gateway, timeout=4)
        try:
            response = chat(connection, marker, prompt, stream)
            body = response.read()
            assert response.status == 200, (marker, response.status, body)
            if stream:
                assert f'"replica":"{expected}"'.encode() in body, body
                assert b'"finish_reason":"stop"' in body and body.count(b"[DONE]") == 1, body
                replica = expected
            else:
                result = json.loads(body)
                assert result["choices"][0]["finish_reason"] == "stop", result
                replica = result["replica"]
                if expected is not None:
                    assert replica == expected, (marker, expected, result)
            forwarded[marker] = replica
            return replica
        finally:
            connection.close()

    wait_status(root, process, urls, (True, True))
    assert_cli_status(inferctl, root, 2)
    assert_health(gateway, 200)
    prompts = {}
    for index in range(32):
        prompt = f"{index:02x} prompt fixture"
        replica = send(f"baseline-{index}", prompt)
        prompts[replica] = prompt
        if set(prompts) == {"A", "B"}:
            break
    assert set(prompts) == {"A", "B"}, prompts

    # These requests share a long prefix but the first response remains open.
    # Read its first chunk before sending the second request to test the lease.
    shared = "common prompt " * 900
    connection = http.client.HTTPConnection(HOST, gateway, timeout=4)
    try:
        response = chat(connection, "parallel-first", shared + "first question", stream=True)
        assert response.status == 200
        first = json.loads(response.readline().removeprefix(b"data: "))["replica"]
        forwarded["parallel-first"] = first
        other = "B" if first == "A" else "A"
        send("parallel-second", shared + "independent question", other)
        (a if first == "A" else b).release_parallel.set()
        assert response.read().count(b"[DONE]") == 1
    finally:
        a.release_parallel.set()
        b.release_parallel.set()
        connection.close()

    def prime_a(label):
        # The single slot can be overwritten by the parallel request or
        # invalidated by an interrupted stream. Establish a fresh match.
        for attempt in range(4):
            marker = f"prime-{label}-{attempt}"
            if send(marker, marker) == "A":
                return marker
        raise AssertionError("A was not available to prime the interruption test")

    if sys.platform == "linux":
        assert_interrupted_stream(gateway, "reset-a", prime_a("reset"),
                                  a.interrupted_streams["reset-a"].set)
        forwarded["reset-a"] = "A"

    assert_interrupted_stream(gateway, "cut-a", prime_a("cut"), a.stop)
    replicas[0] = None
    forwarded["cut-a"] = "A"

    wait_status(root, process, urls, (False, True))
    assert_cli_status(inferctl, root, 1)
    assert_health(gateway, 200)
    send("only-b", prompts["A"], "B")
    send("stream-b", "Fresh stream on B", "B", stream=True)

    a = ReplicaServer("A", ledger, a_port)
    replicas[0] = a
    wait_status(root, process, urls, (True, True))
    b.pause_models.set()
    assert b.probe_arrived.wait(STATUS_TIMEOUT), "B did not receive a models probe"
    start = time.monotonic()
    wait_status(root, process, urls, (True, False), HANG_TIMEOUT)
    assert not b.release_probe.is_set(), "the hung probe was released too early"
    elapsed = time.monotonic() - start
    assert_health(gateway, 200)
    send("only-a", prompts["B"], "A")
    print(f"hung B excluded after {elapsed:.2f}s with A still routable", flush=True)

    # Keep both listeners reachable so either could record an unexpected POST.
    a.pause_models.set()
    wait_status(root, process, urls, (False, False))
    assert_cli_status(inferctl, root, 0)
    assert_health(gateway, 503)
    assert_rejected(gateway, "zero-ready-with-listeners")

    a.stop()
    replicas[0] = None
    b_port = b.server_port
    b.stop()
    replicas[1] = None
    assert_rejected(gateway, "both-absent")
    replicas[0] = ReplicaServer("A", ledger, a_port)
    replicas[1] = ReplicaServer("B", ledger, b_port)
    wait_status(root, process, urls, (True, True))
    assert_cli_status(inferctl, root, 2)
    assert_health(gateway, 200)
    restored_routes = set()
    for index in range(32):
        restored_routes.add(send(f"restored-{index}", f"{index:02x} recovered fixture"))
        if restored_routes == {"A", "B"}:
            break
    assert restored_routes == {"A", "B"}, restored_routes
    actual = Counter(ledger)
    assert actual == Counter(forwarded.items()), (actual, forwarded)
    print(f"{len(ledger)} upstream requests, no replay, both zero-ready requests rejected",
          flush=True)


def check_failover(inferctl, root):
    ledger = []
    replicas = [None, None]
    process = None
    try:
        replicas[0] = ReplicaServer("A", ledger)
        replicas[1] = ReplicaServer("B", ledger)
        gateway, api, unused = reserve_ports()
        write_config(root, gateway, api, unused, [replica.url for replica in replicas])
        with (root / "inferctl.log").open("w", encoding="utf-8") as log:
            process = subprocess.Popen(
                [inferctl, "launch-runtime", "--config", root / "config.json",
                 "--profiles", root / "profiles.json", "--backend", "llama-server"],
                cwd=root, stdout=log, stderr=subprocess.STDOUT)
        check_transitions(inferctl, gateway, root, process, replicas, ledger)
    except Exception:
        log_path = root / "inferctl.log"
        if log_path.is_file():
            print(log_path.read_text(encoding="utf-8", errors="replace")[-12000:], file=sys.stderr)
        raise
    finally:
        if process is not None and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        for replica in replicas:
            if replica is not None:
                replica.stop()


def assert_dispatch_exclusions(gateway, kv_seed, ledger, probes, claims, finishes, lost_reply,
                               worker):
    key = hmac.new(kv_seed.encode(), b"naim-dispatch-reservation-v1", sha256).hexdigest()
    body = json.dumps({
        "model": MODEL, "messages": [{"role": "user", "content": "Long context " * 1200}],
        "stream": False, "max_tokens": 8, "__naim_kv_scope": secrets.token_hex(32),
        "__naim_kv_proof": secrets.token_hex(32),
    }).encode()
    digest = sha256(body).hexdigest()

    def request(stage, capability, binding, excluded=None, marker="reserved", abandon=False):
        proof = hmac.new(key.encode(), json.dumps(
            [stage, capability, binding, digest], separators=(",", ":")).encode(),
            sha256).hexdigest()
        headers = {"Content-Type": "application/json", "X-Test-Id": marker,
                   "X-Naim-Dispatch-Reservation": capability, "X-Naim-Dispatch-Proof": proof}
        if excluded is not None:
            headers["X-Naim-Dispatch-Excluded"] = excluded
        path = CHAT_PATH if stage == "execute" else CHAT_PATH + "/dispatch/prepare"
        with closing(http.client.HTTPConnection(HOST, gateway, timeout=4)) as connection:
            connection.request("POST", path, body, headers)
            if abandon:
                assert worker.json_started.wait(3), "the worker did not receive the request"
                return
            response = connection.getresponse()
            return response.status, json.loads(response.read())

    status, planned = request("prepare", "shadow " + secrets.token_hex(32), "")
    assert status == 200 and planned["replica"] == "localhost", (status, planned, probes)
    assert not ledger, ledger
    probes.clear()
    capability = secrets.token_hex(32)
    excluded = '["localhost"]'
    assert request("prepare", capability, "", excluded)[0] == 403
    status, planned = request("prepare", capability, excluded, excluded)
    assert status == 200 and planned["replica"] == HOST and probes == ["A"], (status, planned, probes)
    assert not ledger, ledger
    binding = planned["replica"] + ":" + planned["nonce"]
    status, result = request("execute", capability, binding)
    assert status == 200 and result["replica"] == "A", (status, result)
    assert request("execute", capability, binding)[0] == 403
    assert claims == [capability], claims
    all_excluded = '["localhost","127.0.0.1"]'
    assert request("prepare", secrets.token_hex(32), all_excluded, all_excluded)[0] == 503
    assert ledger == [("reserved", "A")] and probes == ["A"], (ledger, probes)
    uncertain = secrets.token_hex(32)
    status, planned = request("prepare", uncertain, excluded, excluded)
    assert status == 200
    lost_reply.add(uncertain)
    binding = planned["replica"] + ":" + planned["nonce"]
    assert request("execute", uncertain, binding)[0] == 503
    assert request("execute", uncertain, binding)[0] == 403
    assert claims == [capability, uncertain] and ledger == [("reserved", "A")], (claims, ledger)
    finish_deadline = time.monotonic() + 1
    while len(finishes) != 2 and time.monotonic() < finish_deadline:
        time.sleep(0.01)
    assert finishes == [capability, uncertain], finishes

    short = secrets.token_hex(32)
    status, planned = request("prepare", short, excluded, excluded)
    assert status == 200 and planned["replica"] == HOST
    binding = planned["replica"] + ":" + planned["nonce"]
    status, reply = request("execute", short, binding, marker="short-json")
    assert status == 503 and "choices" not in reply, (status, reply)
    assert request("execute", short, binding, marker="short-json")[0] == 403
    assert claims.count(short) == 1 and ledger.count(("short-json", "A")) == 1

    disconnected = secrets.token_hex(32)
    status, planned = request("prepare", disconnected, excluded, excluded)
    assert status == 200 and planned["replica"] == HOST
    binding = planned["replica"] + ":" + planned["nonce"]
    request("execute", disconnected, binding, marker="disconnect-json", abandon=True)
    time.sleep(0.1)
    assert disconnected not in finishes, finishes
    worker.release_json.set()
    finish_deadline = time.monotonic() + 2
    while disconnected not in finishes and time.monotonic() < finish_deadline:
        time.sleep(0.01)
    assert finishes == [capability, uncertain, disconnected] and short not in finishes, finishes
    assert request("execute", disconnected, binding, marker="disconnect-json")[0] == 403
    assert claims.count(disconnected) == 1 and ledger.count(("disconnect-json", "A")) == 1
    print("Claimed JSON drains after disconnect; truncated JSON retains unknown outcome",
          flush=True)
    print("Blocked warm replica skipped, one execution on the free replica, all-blocked refused",
          flush=True)


def assert_immediate_continuation(gateway, seed, ledger, finishes, blocked_finish,
                                  release_finish, replicas):
    key = hmac.new(seed.encode(), b"naim-dispatch-reservation-v1", sha256).hexdigest()
    scope = secrets.token_hex(32)
    proof = hmac.new(seed.encode(), ("interactive:" + scope).encode(), sha256).hexdigest()
    first, second, malformed = (secrets.token_hex(32) for _ in range(3))
    blocked_finish.add(first)
    for replica in replicas:
        replica.dispatch_slots = 1

    def turn(connection, capability, marker, messages, binding=None):
        body = json.dumps({"model": MODEL, "messages": messages, "stream": True,
                           "max_tokens": 8, "__naim_kv_scope": scope,
                           "__naim_kv_proof": proof}).encode()
        digest = sha256(body).hexdigest()
        stage = "execute" if binding else "prepare"
        signature = hmac.new(key.encode(), json.dumps(
            [stage, capability, binding or "", digest], separators=(",", ":")).encode(),
            sha256).hexdigest()
        path = CHAT_PATH if binding else CHAT_PATH + "/dispatch/prepare"
        connection.request("POST", path, body, {"Content-Type": "application/json",
                           "X-Test-Id": marker, "X-Naim-Dispatch-Reservation": capability,
                           "X-Naim-Dispatch-Proof": signature})
        response = connection.getresponse()
        assert response.status == 200, (marker, stage, response.status)
        if binding:
            return response
        plan = json.loads(response.read())
        assert plan["replica"] == "localhost", plan
        return plan["replica"] + ":" + plan["nonce"]

    messages = [{"role": "user", "content": "Long context " * 1200}]
    with closing(http.client.HTTPConnection(HOST, gateway, timeout=3)) as connection:
        binding = turn(connection, first, "first-turn", messages)
    with closing(http.client.HTTPConnection(HOST, gateway, timeout=3)) as connection:
        response = turn(connection, first, "first-turn", messages, binding)
        assert b"fixture" in response.readline(), "first text waited for the terminal response"
        assert replicas[1].terminal_written.wait(2)
        assert first not in finishes, "finish ran before the complete HTTP response"
        replicas[1].release_terminal.set()
        while True:
            line = response.readline()
            assert line, "missing terminal event"
            if line.strip() == b"data: [DONE]":
                break
        with closing(http.client.HTTPConnection(HOST, gateway, timeout=3)) as followup:
            extended = messages + [{"role": "user", "content": "Continue."}]
            second_binding = turn(followup, second, "second-turn", extended)
        assert not release_finish.is_set(), "the continuation waited for the finish relay"
    with closing(http.client.HTTPConnection(HOST, gateway, timeout=3)) as connection:
        assert b"[DONE]" in turn(connection, second, "second-turn", extended,
                                 second_binding).read()
    assert ledger.count(("first-turn", "B")) == ledger.count(("second-turn", "B")) == 1
    release_finish.set()

    with closing(http.client.HTTPConnection(HOST, gateway, timeout=3)) as connection:
        binding = turn(connection, malformed, "bad-terminal", messages)
    with closing(http.client.HTTPConnection(HOST, gateway, timeout=3)) as connection:
        response = turn(connection, malformed, "bad-terminal", messages, binding)
        try:
            body = response.read()
        except http.client.IncompleteRead as incomplete:
            body = incomplete.partial
        assert b"data: [DONE]\n" not in body, body
    assert malformed not in finishes, finishes
    print("Immediate continuation retained warm replica during delayed finish; malformed DONE did not finish",
          flush=True)


def check_protected_dispatch(inferctl, root):
    ledger, probes = [], []
    claims, finishes, lost_reply = [], [], set()
    seed = secrets.token_hex(32)
    blocked_finish = set()
    release_finish = threading.Event()

    class ClaimRelay(BaseHTTPRequestHandler):
        def log_message(self, *_):
            pass

        def do_POST(self):
            event = self.path.removeprefix("/internal/dispatch/")
            assert event in ("claim", "finish")
            body = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
            capability = self.headers["Authorization"].removeprefix("Bearer ")
            key = hmac.new(seed.encode(), b"naim-dispatch-reservation-v1", sha256).hexdigest()
            signed = [event, capability, body["replica"] + ":" + body["nonce"], body["digest"]]
            expected = hmac.new(key.encode(), json.dumps(signed, separators=(",", ":")).encode(),
                                sha256).hexdigest()
            assert hmac.compare_digest(self.headers["X-Naim-Dispatch-Proof"], expected)
            if event == "claim":
                assert capability not in claims
                claims.append(capability)
                if capability in lost_reply:
                    self.close_connection = True
                    return
            else:
                assert capability in claims
                finishes.append(capability)
                if capability in blocked_finish:
                    release_finish.wait(5)
            self.send_response(204)
            self.end_headers()

    relay = ThreadingHTTPServer((HOST, 0), ClaimRelay)
    relay_thread = threading.Thread(target=relay.serve_forever)
    relay_thread.start()
    replicas = [ReplicaServer(name, ledger) for name in ("A", "B")]
    process = None
    try:
        for replica in replicas:
            replica.dispatch_probes = probes
        gateway, api, unused = reserve_ports()
        urls = (replicas[0].url, f"http://localhost:{replicas[1].server_port}")
        write_config(root, gateway, api, unused, urls)
        path = root / "config.json"
        config = json.loads(path.read_text())
        config["plane"]["protected"] = True
        config["inference"]["enable_prefix_caching"] = True
        path.write_text(json.dumps(config))
        with (root / "inferctl.log").open("w") as log:
            process = subprocess.Popen(
                [inferctl, "launch-runtime", "--config", path, "--profiles", root / "profiles.json",
                 "--backend", "llama-server"], cwd=root, stdout=log, stderr=subprocess.STDOUT,
                env={**os.environ, "NAIM_INFER_KV_KEY": seed,
                     "NAIM_DISPATCH_RELAY_URL": f"http://{HOST}:{relay.server_port}"})
        wait_status(root, process, urls, (True, True))
        assert_dispatch_exclusions(gateway, seed, ledger, probes, claims, finishes, lost_reply,
                                   replicas[0])
        assert_immediate_continuation(gateway, seed, ledger, finishes, blocked_finish,
                                      release_finish, replicas)
    finally:
        release_finish.set()
        if process is not None and process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        for replica in replicas:
            replica.stop()
        relay.shutdown()
        relay.server_close()
        relay_thread.join()


if __name__ == "__main__":
    inferctl_path = Path(sys.argv[1]).resolve()
    with tempfile.TemporaryDirectory(prefix="naim-replica-failover-") as directory:
        check_failover(inferctl_path, Path(directory))
    with tempfile.TemporaryDirectory(prefix="naim-replica-dispatch-") as directory:
        check_protected_dispatch(inferctl_path, Path(directory))

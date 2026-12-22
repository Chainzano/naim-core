#!/usr/bin/env python3
"""Live delegation-network smoke test: ~10 real controller nodes.

Deploys N (default 10) real controller processes (naim-control-server-fixture)
on custom loopback ports, each running its own "plane" model service (a
per-node inference endpoint on its own custom port) plus artificial telemetry
load, wired into a RANDOM gossip topology. Verifies, end to end across real
processes:

  1. snapshot composition + gossip convergence: every node composes and
     persists a network snapshot (network_snapshots) that lists ALL nodes;
  2. leader election: exactly ONE network leader is elected network-wide —
     every node agrees via GET /api/v1/leader/state, the leader is one of the
     nodes and is persisted in SQLite (controller_network_leader setting);
  3. real delegation from an overloaded node: the artificially OVERLOADED node
     (high telemetry load, zero local execution capacity) submits a REAL task;
     the elected leader answers the target query, the follower pairs with the
     proposed controller and the task EXECUTES ON A DIFFERENT NODE — proven by
     the per-node inference-call logs (the delegator's service stays untouched,
     exactly one target's service receives the call with the task input);
  4. strict capability filter: a task requiring a platform nobody reports is
     NOT delegated anywhere (it fails instead of landing on an incompatible
     node) — controllers do not report platform/model yet, so the leader must
     refuse such tasks rather than silently pick a target.

Each node's "plane" = its running model service: the per-node inference HTTP
endpoint + the registered delegation executor profile + the host observation
carrying the plane name and the artificial telemetry. (A full hostd-backed
plane deployment needs real hosts/GPUs and is out of scope for a hermetic
smoke test.) The built-in inference stub is dependency-free and deterministic
(OpenAI-compatible /v1/embeddings answering a hash-derived
"gemma-embedding-tiny"-style vector, plus /v1/execute for the delegation
operations). To run a REAL tiny model instead, pass --inference-command with a
template containing {port} and {model} (e.g. a llama.cpp server command line);
the stub is then not started and the template's process is health-probed.

Task requirements deliberately carry backend+memory only: platform/model are
NOT requested in the happy path because no controller reports them yet (the
strict filter would refuse them — phase 4 asserts exactly that).

Usage:
  python3 tests/delegation_network_smoke_test.py \
      --controller /path/to/naim-control-server-fixture \
      [--nodes 10] [--seed 12345] [--model gemma-embedding-tiny] \
      [--inference-command TEMPLATE] [--keep-logs] \
      [--timeout-gossip 150] [--timeout-election 120] [--timeout-task 90]

ctest registration is OPT-IN (configure with -DNAIM_DELEGATION_NETWORK_SMOKE=ON;
it spawns ~10 controller processes + ~10 model services, TIMEOUT 900).
Exit 0 on success; a descriptive AssertionError (with log dumps) otherwise.
"""

import argparse
import contextlib
import hashlib
import http.server
import json
import os
import random
import shlex
import shutil
import socket
import sqlite3
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

ROOT = "/api/v1/delegation"
ADMIN_TOKEN = "synthetic-session-1"
OPERATION = "llm.generate"
# controller_policy.v1: L2 on for every node, fast gossip, low overload
# threshold so the artificial loads classify clearly.
POLICY = {
    "selection": {
        "l2_enabled": True,
        "delegation_enabled": True,
        "overload_threshold": 0.4,
        "max_snapshot_age_ms": 45000,
    },
    "gossip": {"interval_ms": 400, "peers_per_round": 3},
}


def free_port():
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


def embedding_vector(text, dimensions=64):
    """Deterministic pseudo-embedding (gemma-embedding-tiny style): a stable
    float vector derived from the SHA-256 of the input text."""
    digest = hashlib.sha256(text.encode()).digest()
    vector = []
    for index in range(dimensions):
        byte = digest[index % len(digest)]
        salt = hashlib.sha256(digest + bytes([index])).digest()[0]
        value = ((byte * 31 + salt * 17) % 2000) / 1000.0 - 1.0
        vector.append(round(value, 3))
    return vector


class StubInferenceHandler(http.server.BaseHTTPRequestHandler):
    """OpenAI-compatible stub for a tiny embedding/LLM runtime.

    GET  /health, GET /   -> {"ready": true}  (the executor readiness probe)
    GET  /v1/models       -> the model listing
    POST /v1/embeddings   -> a deterministic pseudo-embedding
    POST /v1/execute      -> the delegation operation result
    """

    service = None  # bound per server instance

    def log_message(self, *_):
        pass

    def _send(self, status, payload):
        body = json.dumps(payload).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path == "/v1/models":
            self._send(200, {"data": [{"id": self.service.model}]})
        else:
            self._send(200, {"ready": True})

    def do_POST(self):
        length = int(self.headers.get("Content-Length", "0"))
        assert length <= (1 << 20), "oversized inference request"
        raw = self.rfile.read(length)
        payload = json.loads(raw) if raw else {}
        self.service.record(self.path, payload)
        if self.path == "/v1/embeddings":
            text = payload.get("input", "")
            if isinstance(text, list):
                text = " ".join(str(item) for item in text)
            self._send(200, {"data": [{"embedding": embedding_vector(str(text)),
                                       "index": 0}],
                             "model": self.service.model})
            return
        # /v1/execute (the delegation executor path) and anything else.
        self._send(200, {"value": "smoke-result:" +
                         hashlib.sha256(
                             json.dumps(payload, sort_keys=True).encode()
                         ).hexdigest()[:16],
                         "operation": payload.get("operation", OPERATION),
                         "model": self.service.model})


class ModelService:
    """The node's running "plane": a tiny model inference endpoint.

    Default: an in-process deterministic stub on a custom port. With
    --inference-command: a REAL runtime process (template with {port}/{model})
    whose readiness the executor probes itself.
    """

    def __init__(self, node_name, model, command=None, workdir=None):
        self.node_name = node_name
        self.model = model
        self.calls = []
        self.port = free_port()
        self.process = None
        self.server = None
        if command:
            argv = shlex.split(command.format(port=self.port, model=model))
            log_path = os.path.join(workdir or tempfile.gettempdir(),
                                    node_name + "-inference.log")
            with open(log_path, "w") as log:
                self.process = subprocess.Popen(argv, stdout=log, stderr=log)
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                if self.process.poll() is not None:
                    with open(log_path) as handle:
                        tail = handle.read()[-2000:]
                    raise RuntimeError(
                        node_name + ": inference runtime exited: " + tail)
                try:
                    with socket.create_connection(
                            ("127.0.0.1", self.port), 1):
                        break
                except OSError:
                    time.sleep(0.2)
            else:
                raise RuntimeError(
                    node_name + ": inference runtime never bound its port")
        else:
            handler = type("BoundHandler", (StubInferenceHandler,),
                           {"service": self})
            self.server = http.server.ThreadingHTTPServer(
                ("127.0.0.1", self.port), handler)
            threading.Thread(target=self.server.serve_forever,
                             daemon=True).start()

    def url(self):
        return "http://127.0.0.1:" + str(self.port)

    def record(self, path, payload):
        self.calls.append((path, payload))

    def execute_calls(self):
        return [call for call in self.calls if call[0] == "/v1/execute"]

    def stop(self):
        if self.server is not None:
            self.server.shutdown()
            self.server.server_close()
        if self.process is not None and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)


def cpu_telemetry_json(load_fraction, total_bytes=8 * 1024 * 1024 * 1024):
    """The controller's cpu-load dimension is 1 - available/total memory
    (node_workload.cpp), so the artificial load IS the memory pressure."""
    available = int(total_bytes * (1.0 - load_fraction))
    return json.dumps({
        "contract_version": 1,
        "degraded": False,
        "source": "smoke-test",
        "collected_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "core_count": 8,
        "utilization_pct": round(load_fraction * 100.0, 1),
        "loadavg_1m": round(load_fraction * 8.0, 2),
        "loadavg_5m": round(load_fraction * 8.0, 2),
        "loadavg_15m": round(load_fraction * 8.0, 2),
        "temperature_c": 0.0,
        "max_temperature_c": 0.0,
        "temperature_available": False,
        "total_memory_bytes": total_bytes,
        "available_memory_bytes": available,
        "used_memory_bytes": total_bytes - available,
    })


def gpu_telemetry_json(used_fraction, total_vram_mb=16384):
    used = int(total_vram_mb * used_fraction)
    return json.dumps({
        "contract_version": 1,
        "degraded": False,
        "source": "smoke-test",
        "backend": "cuda",
        "collected_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "devices": [{
            "gpu_device": "gpu-0",
            "total_vram_mb": total_vram_mb,
            "used_vram_mb": used,
            "free_vram_mb": total_vram_mb - used,
            "gpu_utilization_pct": round(used_fraction * 100.0, 1),
            "temperature_c": 0,
            "temperature_available": False,
            "processes": [],
        }],
    })


def seed_database(db_path, node_name, plane_name, cpu_fraction):
    """Users + session tokens, the L2 policy setting and the artificial-load
    host observation (the node's running-plane telemetry)."""
    with sqlite3.connect(db_path) as connection:
        connection.execute(
            "INSERT INTO users(id,username,role) VALUES(1,'test-admin','admin')")
        connection.execute(
            "INSERT INTO users(id,username,role) VALUES(2,'test-user','viewer')")
        for owner in (1, 2):
            token = "synthetic-session-" + str(owner)
            connection.execute(
                "INSERT INTO auth_sessions(token_hash,user_id,session_kind,"
                "expires_at) VALUES(?,?,'web','2099-01-01 00:00:00')",
                (hashlib.sha256(token.encode()).hexdigest(), owner))
        connection.execute(
            "INSERT INTO controller_settings(setting_key, setting_value,"
            " updated_at) VALUES('controller_policy.v1', ?,"
            " CURRENT_TIMESTAMP) ON CONFLICT(setting_key) DO UPDATE SET"
            " setting_value = excluded.setting_value,"
            " updated_at = CURRENT_TIMESTAMP",
            (json.dumps(POLICY),))
        connection.execute(
            "INSERT INTO host_observations(node_name, plane_name, status,"
            " cpu_telemetry_json, gpu_telemetry_json, heartbeat_at,"
            " updated_at) VALUES(?,?,?,?,?,CURRENT_TIMESTAMP,"
            "CURRENT_TIMESTAMP)",
            (node_name, plane_name, "applied",
             cpu_telemetry_json(cpu_fraction), gpu_telemetry_json(0.05)))


def profile(operation, endpoint, slots, model):
    """The delegation executor profile registered via PUT /executors.

    task_executor.cpp derives the advertised capability from it:
    available_slots = slots when the node's load is below the overload
    threshold, ready = a live probe of the endpoint.
    """
    return {
        "operation": operation, "runtime": "smoke-tiny-model",
        "backend": "cuda", "platform": "linux/amd64", "model": model,
        "slots": slots, "memory_bytes": 8192, "allowed_user_ids": [1],
        "endpoint": endpoint, "path": "/v1/execute", "driver": "http",
        "request_template": {"operation": operation},
        "input_schema": {
            "type": "object", "additionalProperties": False,
            "properties": {"text": {"type": "string", "maxLength": 200},
                           "stream": {"type": "boolean", "default": False}},
            "required": ["text"],
        },
        "input_bindings": {"text": "/text", "stream": "/stream"},
    }


def task(identifier, requirements, text):
    return {
        "id": identifier, "operation": OPERATION,
        "requirements": requirements,
        "input": {"text": text, "stream": False},
        "deadline_ms": int(time.time() * 1000) + 90000,
    }


def wait_task(endpoint, token, identifier, timeout):
    deadline = time.monotonic() + timeout
    cursor = 0
    events = []
    while time.monotonic() < deadline:
        state = expect(request(endpoint, ROOT + "/tasks/" + identifier +
                               "?after=" + str(cursor), token=token), 200)
        for event in state.get("events", []):
            assert event["sequence"] == cursor + 1, state
            cursor = event["sequence"]
            events.append(event["payload"])
        if state["phase"] not in ["running", "reserved", "dispatching",
                                  "uncertain"]:
            if not state.get("has_more_events", False):
                return state, events
        time.sleep(0.05)
    raise AssertionError("task " + identifier + " did not reach a terminal "
                         "phase within " + str(timeout) + "s")


class Node:
    """One real controller process + its model service."""

    def __init__(self, name, cpu_fraction, slots):
        self.name = name
        self.cpu_fraction = cpu_fraction
        self.slots = slots
        self.seed_urls = []          # [(gossip name, endpoint)]
        self.plane_name = "smoke-plane-" + name
        self.port = None
        self.endpoint = None
        self.directory = None
        self.db_path = None
        self.log_path = None
        self.process = None
        self.service = None

    def alive(self):
        return self.process is not None and self.process.poll() is None

    def log_tail(self, lines=40):
        try:
            with open(self.log_path) as handle:
                return "".join(handle.readlines()[-lines:])
        except OSError:
            return "<no log>"

    def setting(self, key):
        with sqlite3.connect(self.db_path) as connection:
            row = connection.execute(
                "SELECT setting_value FROM controller_settings"
                " WHERE setting_key = ?", (key,)).fetchone()
        return row[0] if row else None

    def latest_snapshot_names(self):
        """The controller names in the node's newest persisted network
        snapshot (None when no snapshot was composed yet). The payload's
        `nodes` is a LIST of state objects (controller_name / load.node_name);
        a name-keyed map is accepted defensively."""
        with sqlite3.connect(self.db_path) as connection:
            row = connection.execute(
                "SELECT payload_json FROM network_snapshots"
                " ORDER BY captured_at_ms DESC, id DESC LIMIT 1").fetchone()
        if row is None:
            return None
        payload = json.loads(row[0])
        nodes = payload.get("nodes", payload) if isinstance(payload, dict)             else payload
        names = set()
        if isinstance(nodes, dict):
            names = {str(key) for key in nodes}
        elif isinstance(nodes, list):
            for element in nodes:
                if not isinstance(element, dict):
                    continue
                name = element.get("controller_name")
                if not name:
                    load = element.get("load")
                    if isinstance(load, dict):
                        name = load.get("node_name")
                if name:
                    names.add(str(name))
        return names


class HeartbeatRefresher:
    """Keeps the seeded host observations' heartbeat fresh, so the artificial
    load stays inside the snapshot-freshness window (max_snapshot_age_ms) for
    the whole run: the controller recomputes node load from the observation
    heartbeat on every gossip round and snapshot capture, and a stale
    heartbeat would make every node ineligible for the election."""

    def __init__(self, nodes, interval_seconds=10.0):
        self.nodes = nodes
        self.interval_seconds = interval_seconds
        self.stop_event = threading.Event()
        self.thread = threading.Thread(target=self._run, daemon=True)

    def start(self):
        self.thread.start()

    def _run(self):
        while not self.stop_event.wait(self.interval_seconds):
            for node in self.nodes:
                try:
                    connection = sqlite3.connect(node.db_path, timeout=5.0)
                    try:
                        connection.execute("PRAGMA busy_timeout=5000")
                        connection.execute(
                            "UPDATE host_observations SET"
                            " heartbeat_at = CURRENT_TIMESTAMP,"
                            " updated_at = CURRENT_TIMESTAMP")
                        connection.commit()
                    finally:
                        connection.close()
                except sqlite3.Error:
                    pass  # a locked database is retried on the next tick

    def stop(self):
        self.stop_event.set()
        self.thread.join(timeout=5)


def stop_process(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait(timeout=5)


def wait_health(node, timeout):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        assert node.alive(), (node.name + ": controller exited during "
                              "startup\n" + node.log_tail())
        try:
            if request(node.endpoint, "/health")[0] == 200:
                return
        except OSError:
            pass
        time.sleep(0.1)
    raise AssertionError(node.name + ": controller did not become healthy "
                         "within " + str(timeout) + "s\n" + node.log_tail())


def build_topology(names, rng):
    """Random connections: every node seeds 2-4 random other nodes."""
    topology = {}
    for name in names:
        others = [other for other in names if other != name]
        topology[name] = rng.sample(
            others, k=min(len(others), rng.randint(2, 4)))
    return topology


def deploy_node(node, controller_bin, model, inference_command, work,
                cleanup):
    node.directory = os.path.join(work, node.name)
    os.makedirs(node.directory, exist_ok=True)
    node.db_path = os.path.join(node.directory, "controller.sqlite")
    node.log_path = os.path.join(node.directory, "controller.log")
    result = subprocess.run(
        [str(controller_bin), "init-db", "--db", node.db_path],
        cwd=node.directory, capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, \
        node.name + ": init-db failed: " + result.stderr
    seed_database(node.db_path, node.name, node.plane_name, node.cpu_fraction)
    node.service = ModelService(node.name, model,
                                command=inference_command,
                                workdir=node.directory)
    cleanup.callback(node.service.stop)
    seeds = ",".join(name + "=" + url for name, url in node.seed_urls)
    environment = {**os.environ,
                   "NAIM_HOSTD_NODE_NAME": "smoke-" + node.name,
                   "NAIM_CONTROLLER_NAME": node.name,
                   "NAIM_CONTROLLER_URL": node.endpoint,
                   "NAIM_CONTROLLER_GOSIP_SEEDS": seeds}
    log = open(node.log_path, "w")
    node.process = subprocess.Popen(
        ["setpriv", "--pdeathsig", "KILL", str(controller_bin), "serve",
         "--db", node.db_path, "--listen-host", "127.0.0.1",
         "--listen-port", str(node.port)],
        cwd=node.directory, stdout=log, stderr=log, env=environment)
    cleanup.callback(stop_process, node.process)
    wait_health(node, 60)
    expect(request(node.endpoint, ROOT + "/executors", "PUT",
                   [profile(OPERATION, node.service.url(), node.slots, model)],
                   ADMIN_TOKEN), 200)


def dump_diagnostics(nodes, work):
    print("\n=== diagnostics ===", file=sys.stderr)
    print("work directory: " + work, file=sys.stderr)
    for node in nodes:
        print("--- " + node.name + " (" +
              ("alive" if node.alive() else "DEAD") + ") ---", file=sys.stderr)
        print(node.log_tail(), file=sys.stderr)
        if node.service is not None:
            print("inference calls: " + str(len(node.service.calls)),
                  file=sys.stderr)


def phase_gossip_convergence(nodes, timeout):
    """Every node composes a network snapshot listing ALL nodes — the
    snapshot is the election input, so its composition proves the gossip
    views converged."""
    deadline = time.monotonic() + timeout
    names = {node.name for node in nodes}
    missing = {}
    while time.monotonic() < deadline:
        for node in nodes:
            assert node.alive(), (node.name + ": controller died during "
                                  "convergence\n" + node.log_tail())
        missing = {}
        for node in nodes:
            seen = node.latest_snapshot_names()
            if seen is None:
                missing[node.name] = "no snapshot yet"
            elif not names <= seen:
                missing[node.name] = sorted(names - seen)
        if not missing:
            return
        time.sleep(2.0)
    raise AssertionError("snapshots did not converge within " + str(timeout) +
                         "s; per-node missing: " + json.dumps(missing))


def phase_election(nodes, timeout):
    """Exactly one leader, agreed by every node, persisted in SQLite."""
    deadline = time.monotonic() + timeout
    states = {}
    while time.monotonic() < deadline:
        for node in nodes:
            assert node.alive(), (node.name + ": controller died during "
                                  "election\n" + node.log_tail())
            states[node.name] = expect(
                request(node.endpoint, "/api/v1/leader/state"), 200)
        elected = {name: state.get("leader", "")
                   for name, state in states.items() if state.get("leader")}
        persisted = {node.name: (node.setting("controller_network_leader")
                                 or "") for node in nodes}
        if (len(elected) == len(nodes) and len(set(elected.values())) == 1
                and all(persisted[name] == leader
                        for name, leader in elected.items())):
            leader = next(iter(elected.values()))
            assert leader in {node.name for node in nodes}, \
                "the elected leader is not one of the nodes: " + leader
            local = {name for name, state in states.items()
                     if state.get("is_local_leader")}
            assert local == {leader}, ("is_local_leader mismatch", local,
                                       leader)
            return leader
        time.sleep(2.0)
    raise AssertionError("no single persisted leader within " + str(timeout) +
                         "s; states=" + json.dumps(states))


def phase_delegation(nodes, delegator, timeout):
    """The overloaded zero-capacity delegator submits a REAL task; it must
    execute on exactly one OTHER ready node (proven by the per-node
    inference-call logs)."""
    baseline = {node.name: len(node.service.execute_calls()) for node in nodes}
    text = "smoke-delegated-task-0001"
    requirements = {"backend": "cuda", "memory_bytes": 4096}
    submitted = expect(request(delegator.endpoint, ROOT + "/tasks", "POST",
                               task("smoke-delegated-1", requirements, text),
                               ADMIN_TOKEN), 202)
    assert submitted.get("id") == "smoke-delegated-1", submitted
    state, _ = wait_task(delegator.endpoint, ADMIN_TOKEN, "smoke-delegated-1",
                         timeout)
    assert state["phase"] == "completed", \
        ("the delegated task did not complete", state)
    assert not delegator.service.execute_calls()[baseline[delegator.name]:], \
        "the overloaded delegator executed the task locally"
    executed = [node for node in nodes
                if len(node.service.execute_calls()) > baseline[node.name]]
    assert len(executed) == 1, ("expected exactly one executing node",
                                [node.name for node in executed])
    target = executed[0]
    assert target.name != delegator.name
    calls = target.service.execute_calls()[baseline[target.name]:]
    assert any(text in json.dumps(payload) for _, payload in calls), \
        ("the target did not receive the task input", calls)
    assert target.slots > 0 and target.cpu_fraction < 0.4, \
        "the target was not a ready node"
    return target.name


def phase_strict_capabilities(nodes, delegator):
    """A task requiring a platform nobody reports must be REFUSED (503
    no_capacity), never silently delegated to an incompatible node."""
    baseline = sum(len(node.service.execute_calls()) for node in nodes)
    requirements = {"backend": "cuda", "platform": "linux-arm64",
                    "memory_bytes": 4096}
    response = request(delegator.endpoint, ROOT + "/tasks", "POST",
                       task("smoke-strict-1", requirements,
                            "platform-requirement-task"), ADMIN_TOKEN)
    assert response[0] == 503, \
        ("a platform-required task must be refused with 503, got", response)
    assert response[1].get("error", {}).get("code") == "no_capacity", response
    after = sum(len(node.service.execute_calls()) for node in nodes)
    assert after == baseline, "the refused task executed somewhere anyway"


def main():
    parser = argparse.ArgumentParser(
        description="Live ~10-node delegation-network smoke test (see the "
                    "module docstring).")
    parser.add_argument("--controller", required=True,
                        help="path to the naim-control-server-fixture binary")
    parser.add_argument("--nodes", type=int, default=10)
    parser.add_argument("--seed", type=int, default=None,
                        help="topology RNG seed (default: random, printed)")
    parser.add_argument("--model", default="gemma-embedding-tiny")
    parser.add_argument("--inference-command", default=None,
                        help="optional REAL runtime command template with "
                             "{port} and {model} placeholders; default: the "
                             "built-in deterministic stub")
    parser.add_argument("--keep-logs", action="store_true")
    parser.add_argument("--timeout-gossip", type=int, default=150)
    parser.add_argument("--timeout-election", type=int, default=120)
    parser.add_argument("--timeout-task", type=int, default=90)
    options = parser.parse_args()

    assert options.nodes >= 3, "--nodes must be at least 3"
    assert os.path.exists(options.controller), \
        "controller binary not found: " + options.controller
    seed = options.seed if options.seed is not None \
        else random.randrange(1, 2 ** 31)
    rng = random.Random(seed)
    print("delegation-network-smoke: seed=" + str(seed) +
          " nodes=" + str(options.nodes) + " model=" + options.model)

    work = tempfile.mkdtemp(prefix="naim-delegation-network-")
    cleanup = contextlib.ExitStack()
    nodes = []
    try:
        names = ["node-%02d" % index for index in range(options.nodes)]
        for index, name in enumerate(names):
            if index == 0:
                # The delegator: artificially overloaded, zero local capacity.
                nodes.append(Node(name, cpu_fraction=0.95, slots=0))
            else:
                nodes.append(Node(name, cpu_fraction=rng.uniform(0.08, 0.30),
                                  slots=2))
        for node in nodes:
            node.port = free_port()
            node.endpoint = "http://127.0.0.1:" + str(node.port)
        topology = build_topology(names, rng)
        by_name = {node.name: node for node in nodes}
        for node in nodes:
            node.seed_urls = [(peer, by_name[peer].endpoint)
                              for peer in topology[node.name]]
        for node in nodes:
            deploy_node(node, options.controller, options.model,
                        options.inference_command, work, cleanup)
            print("deployed " + node.name + " " + node.endpoint + " seeds=" +
                  str(len(node.seed_urls)) + " cpu=" +
                  ("%.2f" % node.cpu_fraction) + " slots=" + str(node.slots))
        refresher = HeartbeatRefresher(nodes)
        refresher.start()
        cleanup.callback(refresher.stop)
        delegator = nodes[0]
        started = time.monotonic()
        phase_gossip_convergence(nodes, options.timeout_gossip)
        print("gossip converged: every node's snapshot lists all " +
              str(options.nodes) + " nodes (" +
              ("%.1fs" % (time.monotonic() - started)) + ")")
        leader = phase_election(nodes, options.timeout_election)
        print("leader elected and persisted on every node: " + leader)
        target = phase_delegation(nodes, delegator, options.timeout_task)
        print("overloaded " + delegator.name + " delegated a real task; " +
              "it executed on " + target)
        phase_strict_capabilities(nodes, delegator)
        print("strict capability filter held: a platform-required task was "
              "refused (503 no_capacity), nothing executed")
        print("Delegation network smoke PASSED: " + str(options.nodes) +
              " nodes | leader=" + leader + " | delegated task executed on " +
              target + " | delegator " + delegator.name +
              " stayed local-free")
        if options.keep_logs:
            print("logs kept at " + work)
        else:
            shutil.rmtree(work, ignore_errors=True)
        return 0
    except BaseException:
        dump_diagnostics(nodes, work)
        print("work directory kept for inspection: " + work, file=sys.stderr)
        raise
    finally:
        cleanup.close()


if __name__ == "__main__":
    sys.exit(main())
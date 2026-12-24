#!/usr/bin/env python3
"""Live delegation-network smoke test: ~10 real controller nodes running a
REAL tiny model.

Deploys N (default 10) real controller processes (naim-control-server-fixture)
on custom loopback ports. Every node hosts its OWN real inference server: a
llama.cpp server (CPU-only, `-ngl 0`, so it never contends with any other
inference already running on this machine) loading the real gemma-3-270m-it
model (~290MB GGUF, downloaded once and cached under /tmp/naim-smoke-models).
There are NO stubs and no conditional mock modes: the model really loads,
really generates, and the delegated task really executes on the target node —
the test decodes the model's actual OpenAI response out of the target's
deleagation journal and asserts on it.

The network is wired with a full mesh (every node explicitly approves and seeds
all other nodes in random order), artificial telemetry load (memory-pressure CPU load written
into each node's host observations and kept fresh by a heartbeat refresher),
and the L2 policy (controller_policy.v1: selection.l2_enabled +
delegation_enabled) enabled on every node. Each node's "plane" = its running
model service + the registered delegation executor profile + its host
observation. Verified end to end across real processes:

  1. snapshot composition + gossip convergence: every node composes and
     persists a network snapshot listing ALL nodes;
  2. leader election: exactly ONE network leader, agreed by every node via
     GET /api/v1/leader/state and persisted in SQLite;
  3. real delegation: the artificially OVERLOADED zero-capacity node submits
     a REAL llm.generate task; the leader selects a target, the nodes pair,
     and the task EXECUTES ON A DIFFERENT NODE — proven by that node's
     delegation journal holding the completed task whose base64 result
     decodes to the real model's OpenAI completion (non-empty generated text
     that is not an echo of the prompt);
  4. strict capability filter: a task requiring a platform nobody reports is
     REFUSED (503 no_capacity), never silently mis-delegated.

IMPORTANT: this machine may already run other inference (e.g. on a standard
port) — the test NEVER touches it: every node binds its own free custom port
and only processes started by this test are terminated.

Usage:
  python3 -u tests/delegation_network_smoke_test.py \
      --controller /path/to/naim-control-server-fixture \
      [--nodes 10] [--seed 12345] [--keep-logs] \
      [--llama-server /usr/bin/llama-server] \
      [--model-file /tmp/naim-smoke-models/gemma-3-270m-it-Q8_0.gguf] \
      [--timeout-gossip 150] [--timeout-election 120] [--timeout-task 180]

ctest registration is OPT-IN (-DNAIM_DELEGATION_NETWORK_SMOKE=ON; TIMEOUT
900). Exit 0 on success; a descriptive AssertionError (with log dumps)
otherwise.
"""

import argparse
import base64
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
MODEL_NAME = "gemma-3-270m-it"
MODEL_URL = ("https://huggingface.co/ggml-org/gemma-3-270m-it-GGUF"
             "/resolve/main/gemma-3-270m-it-Q8_0.gguf")
DEFAULT_MODEL_FILE = "/tmp/naim-smoke-models/gemma-3-270m-it-Q8_0.gguf"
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


class RealModelService:
    """The node's running "plane": a REAL llama.cpp inference server hosting
    the real tiny model on its own custom port.

    CPU-only (-ngl 0): this machine may already run other inference (which
    must not be touched), so the test never claims GPU layers. Readiness is
    proven by a real warm-up generation before the controller is allowed to
    probe it.
    """

    def __init__(self, node_name, model_file, llama_server, workdir,
                 threads=4):
        self.node_name = node_name
        self.port = free_port()
        self.url = "http://127.0.0.1:" + str(self.port)
        self.log_path = os.path.join(workdir, node_name + "-inference.log")
        self.log_handle = open(self.log_path, "w")
        self.process = subprocess.Popen(
            [str(llama_server), "-m", str(model_file),
             "--host", "127.0.0.1", "--port", str(self.port),
             "-ngl", "0", "-t", str(threads), "-c", "2048"],
            cwd=workdir, stdout=self.log_handle, stderr=subprocess.STDOUT)
        self._wait_healthy()
        self._warm_up()

    def _tail(self):
        try:
            with open(self.log_path) as handle:
                return handle.read()[-2000:]
        except OSError:
            return "<no log>"

    def _wait_healthy(self):
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError(self.node_name +
                                   ": llama-server exited: " + self._tail())
            try:
                with urllib.request.urlopen(self.url + "/health",
                                            timeout=3) as response:
                    if response.status == 200:
                        return
            except (OSError, urllib.error.HTTPError):
                pass
            time.sleep(0.5)
        raise RuntimeError(self.node_name +
                           ": llama-server never became healthy: " +
                           self._tail())

    def _warm_up(self):
        # One tiny REAL generation proves the model is loaded and the chat
        # template works before the controller's readiness probe runs.
        body = json.dumps({"messages": [{"role": "user", "content": "ping"}],
                           "stream": False, "max_tokens": 1}).encode()
        deadline = time.monotonic() + 180
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError(self.node_name +
                                   ": llama-server died during warm-up: " +
                                   self._tail())
            try:
                request = urllib.request.Request(
                    self.url + "/v1/chat/completions", body,
                    {"Content-Type": "application/json"}, method="POST")
                with urllib.request.urlopen(request, timeout=60) as response:
                    if response.status == 200:
                        return
            except (OSError, urllib.error.HTTPError):
                pass
            time.sleep(1.0)
        raise RuntimeError(self.node_name +
                           ": the model never completed a warm-up generation: " +
                           self._tail())

    def log_tail(self, lines=30):
        try:
            with open(self.log_path) as handle:
                return "".join(handle.readlines()[-lines:])
        except OSError:
            return "<no log>"

    def stop(self):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=15)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        self.log_handle.close()


def ensure_model(model_file, model_url):
    """Return the path to the REAL model GGUF, downloading it once (cached
    under /tmp) when missing. There is no stub fallback: the test always runs
    a real model."""
    model_file = os.path.abspath(os.path.expanduser(model_file))
    if os.path.exists(model_file) and \
            os.path.getsize(model_file) > (100 * 1024 * 1024):
        return model_file
    os.makedirs(os.path.dirname(model_file) or ".", exist_ok=True)
    print("downloading the real model once: " + model_url)
    print("        -> " + model_file)
    result = subprocess.run(["curl", "-sL", "--fail", "-o", model_file,
                             model_url], timeout=1800)
    assert result.returncode == 0 and \
        os.path.exists(model_file) and \
        os.path.getsize(model_file) > (100 * 1024 * 1024), \
        "model download failed: " + model_file
    return model_file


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
        # CPU-only telemetry: the nodes really run the model on CPU (-ngl 0),
        # so they honestly report gpu_count=0 and the delegated tasks require
        # backend "cpu".
        connection.execute(
            "INSERT INTO host_observations(node_name, plane_name, status,"
            " cpu_telemetry_json, heartbeat_at, updated_at)"
            " VALUES(?,?,?,?,CURRENT_TIMESTAMP,CURRENT_TIMESTAMP)",
            (node_name, plane_name, "applied", cpu_telemetry_json(cpu_fraction)))


def profile(operation, endpoint, slots, model):
    """The delegation executor profile for the node's REAL llama.cpp server.

    ExecutorProfile::BuildRequest copies each bound task-input field into the
    request_template at its JSON pointer, so the template is an OpenAI chat
    completion body and the task text lands in messages[0].content. The
    capability is derived from the profile: available_slots = slots while the
    node load stays below the overload threshold; ready = GET endpoint +
    /health (llama-server answers it).
    """
    return {
        "operation": operation, "runtime": model,
        "backend": "cpu", "platform": "linux/amd64", "model": model,
        "slots": slots, "memory_bytes": 8192, "allowed_user_ids": [1],
        "endpoint": endpoint, "path": "/v1/chat/completions", "driver": "http",
        "request_template": {
            "messages": [{"role": "user", "content": ""}],
            "stream": False, "max_tokens": 64, "temperature": 0.7,
        },
        "input_schema": {
            "type": "object", "additionalProperties": False,
            "properties": {"text": {"type": "string", "maxLength": 400}},
            "required": ["text"],
        },
        "input_bindings": {"text": "/messages/0/content"},
    }


def task(identifier, requirements, text):
    return {
        "id": identifier, "operation": OPERATION,
        "requirements": requirements,
        "input": {"text": text},
        "deadline_ms": int(time.time() * 1000) + 120000,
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


def read_delegation_rows(db_path, sql, params, attempts=20):
    """Read rows from a delegation journal WITHOUT contending with the
    controller's own connection (which can hold the database locked for a
    long time): copy the database file to a snapshot and read the copy. A
    torn copy (racing a concurrent write) is retried."""
    last_error = None
    for _attempt in range(attempts):
        snapshot = db_path + ".test-copy"
        try:
            shutil.copy2(db_path, snapshot)
            for suffix in ("-wal", "-shm"):
                sidecar = db_path + suffix
                if os.path.exists(sidecar):
                    shutil.copy2(sidecar, snapshot + suffix)
            connection = sqlite3.connect(snapshot)
            try:
                return connection.execute(sql, params).fetchall()
            finally:
                connection.close()
        except (sqlite3.Error, OSError) as error:
            last_error = error
            time.sleep(0.5)
        finally:
            for path in (snapshot, snapshot + "-wal", snapshot + "-shm"):
                try:
                    os.remove(path)
                except OSError:
                    pass
    raise AssertionError("delegation journal unreadable (" + db_path +
                         "): " + str(last_error))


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
        if self.log_path is None:
            return "<no log>"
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
    """Each report must come directly from the approved controller."""
    topology = {}
    for name in names:
        others = [other for other in names if other != name]
        topology[name] = rng.sample(others, k=len(others))
    return topology


def deploy_node(node, controller_bin, model_file, llama_server, work,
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
    node.service = RealModelService(node.name, model_file, llama_server,
                                    node.directory)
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
                   [profile(OPERATION, node.service.url, node.slots,
                            MODEL_NAME)],
                   ADMIN_TOKEN), 200)


def dump_diagnostics(nodes, work):
    print("\n=== diagnostics ===", file=sys.stderr)
    print("work directory: " + work, file=sys.stderr)
    for node in nodes:
        print("--- " + node.name + " (" +
              ("alive" if node.alive() else "DEAD") + ") ---", file=sys.stderr)
        print(node.log_tail(), file=sys.stderr)
        if node.service is not None:
            print("--- " + node.name + " model service log ---",
                  file=sys.stderr)
            print(node.service.log_tail(), file=sys.stderr)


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
    """The overloaded zero-capacity delegator submits a REAL llm.generate
    task. It must execute on exactly one OTHER node — proven by that node's
    delegation journal holding the completed internal task whose base64
    result decodes to the REAL model's OpenAI completion."""
    text = ("You are a node in a distributed control-plane smoke test. "
            "Reply with one short sentence confirming that the delegated "
            "task reached you.")
    requirements = {"backend": "cpu", "memory_bytes": 4096}
    submitted = expect(request(delegator.endpoint, ROOT + "/tasks", "POST",
                               task("smoke-delegated-1", requirements, text),
                               ADMIN_TOKEN), 202)
    assert submitted.get("id") == "smoke-delegated-1", submitted
    state, _ = wait_task(delegator.endpoint, ADMIN_TOKEN, "smoke-delegated-1",
                         timeout)
    assert state["phase"] == "completed",         ("the delegated task did not complete", state)
    # The delegator's outbound journal names the peer fingerprint and the
    # internal task id the target generated.
    rows = read_delegation_rows(
        delegator.db_path + ".delegation",
        "SELECT peer, state FROM outbound WHERE id = ?",
        ("smoke-delegated-1",))
    assert rows, "the delegator has no outbound record"
    peer_fingerprint, state_json = rows[0]
    internal_id = json.loads(state_json).get("id")
    assert internal_id, ("no internal task id in the outbound state",
                         state_json)
    # Exactly one node's delegation journal holds that internal task; only
    # the executor recorded a result.
    executors = []
    result_body = None
    for node in nodes:
        journal = node.db_path + ".delegation"
        if not os.path.exists(journal):
            continue
        task_rows = read_delegation_rows(
            journal, "SELECT phase, result FROM tasks WHERE id = ?",
            (internal_id,))
        if task_rows:
            task_row = task_rows[0]
            executors.append(node)
            if task_row[1]:
                assert task_row[0] == "completed", (node.name, task_row[0])
                result_body = task_row[1]
    assert len(executors) == 1, ("expected exactly one executing node",
                                 [node.name for node in executors])
    target = executors[0]
    assert target.name != delegator.name
    assert result_body, "the executing node recorded no result"
    # The result is the executor proxy's capture of the REAL model's HTTP
    # response: decode the base64 body and assert on the actual completion.
    result = json.loads(result_body)
    completion = json.loads(base64.b64decode(result["body_base64"]).decode())
    assert completion.get("model"), "the completion carries no model field"
    content = completion["choices"][0]["message"]["content"]
    assert isinstance(content, str) and content.strip(),         ("the model generated no text", completion)
    assert content.strip() != text.strip(),         "the prompt was echoed back instead of being generated"
    assert target.slots > 0 and target.cpu_fraction < 0.4,         "the target was not a ready node"
    return target.name, content.strip()


def phase_strict_capabilities(nodes, delegator):
    """A task requiring a platform nobody reports must be REFUSED (503
    no_capacity), never silently delegated to an incompatible node."""
    requirements = {"backend": "cpu", "platform": "linux-arm64",
                    "memory_bytes": 4096}
    response = request(delegator.endpoint, ROOT + "/tasks", "POST",
                       task("smoke-strict-1", requirements,
                            "platform-requirement-task"), ADMIN_TOKEN)
    assert response[0] == 503, \
        ("a platform-required task must be refused with 503, got", response)
    assert response[1].get("error", {}).get("code") == "no_capacity", response


def main():
    parser = argparse.ArgumentParser(
        description="Live ~10-node delegation-network smoke test (see the "
                    "module docstring).")
    parser.add_argument("--controller", required=True,
                        help="path to the naim-control-server-fixture binary")
    parser.add_argument("--nodes", type=int, default=10)
    parser.add_argument("--seed", type=int, default=None,
                        help="topology RNG seed (default: random, printed)")
    parser.add_argument("--llama-server", default=None,
                        help="llama.cpp server binary (default: llama-server "
                             "from PATH)")
    parser.add_argument("--model-file", default=DEFAULT_MODEL_FILE,
                        help="path to the REAL model GGUF (downloaded once "
                             "to this path when missing)")
    parser.add_argument("--model-url", default=MODEL_URL,
                        help="download URL for the real model GGUF")
    parser.add_argument("--keep-logs", action="store_true")
    parser.add_argument("--timeout-gossip", type=int, default=150)
    parser.add_argument("--timeout-election", type=int, default=120)
    parser.add_argument("--timeout-task", type=int, default=180)
    options = parser.parse_args()

    assert options.nodes >= 3, "--nodes must be at least 3"
    assert os.path.exists(options.controller), \
        "controller binary not found: " + options.controller
    # deploy_node launches the controller with cwd=<node dir>, so a
    # relative --controller path would not resolve; pin it to absolute.
    options.controller = os.path.abspath(options.controller)
    llama_server = options.llama_server or shutil.which("llama-server")
    assert llama_server, \
        "llama-server not found (install llama.cpp or pass --llama-server)"
    model_file = ensure_model(options.model_file, options.model_url)
    seed = options.seed if options.seed is not None \
        else random.randrange(1, 2 ** 31)
    rng = random.Random(seed)
    print("delegation-network-smoke: seed=" + str(seed) +
          " nodes=" + str(options.nodes) + " model=" + MODEL_NAME)
    print("model file: " + model_file + " | llama-server: " + str(llama_server))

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
            deploy_node(node, options.controller, model_file, llama_server,
                        work, cleanup)
            print("deployed " + node.name + " " + node.endpoint + " seeds=" +
                  str(len(node.seed_urls)) + " cpu=" +
                  ("%.2f" % node.cpu_fraction) + " slots=" + str(node.slots))
        refresher = HeartbeatRefresher(nodes)
        refresher.start()
        cleanup.callback(refresher.stop)
        identities = {n.name: expect(request(n.endpoint, ROOT + "/identity",
                                              token=ADMIN_TOKEN), 200) for n in nodes}
        policy = {"send_operations": [OPERATION], "receive_operations": [OPERATION],
                  "max_concurrent": 2, "max_duration_ms": 60000}
        for node in nodes:
            for peer, url in node.seed_urls:
                expect(request(node.endpoint, ROOT + "/peers", "POST",
                               {"identity": identities[peer], "endpoint": url,
                                "policy": policy}, ADMIN_TOKEN), 201)
        delegator = nodes[0]
        started = time.monotonic()
        phase_gossip_convergence(nodes, options.timeout_gossip)
        print("gossip converged: every node's snapshot lists all " +
              str(options.nodes) + " nodes (" +
              ("%.1fs" % (time.monotonic() - started)) + ")")
        leader = phase_election(nodes, options.timeout_election)
        print("leader elected and persisted on every node: " + leader)
        target, generated = phase_delegation(
            nodes, delegator, options.timeout_task)
        print("overloaded " + delegator.name + " delegated a REAL task; it " +
              "executed on " + target + " | model reply: " +
              generated[:120].replace(chr(10), " "))
        phase_strict_capabilities(nodes, delegator)
        print("strict capability filter held: a platform-required task was "
              "refused (503 no_capacity), nothing executed")
        print("Delegation network smoke PASSED: " + str(options.nodes) +
              " nodes | leader=" + leader + " | real task executed on " +
              target + " | delegator " + delegator.name +
              " stayed local-free | model=" + MODEL_NAME)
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
"""A real control server process on a new, seeded database."""

import base64
import contextlib
import hashlib
import http.client
import json
import os
from pathlib import Path
import socket
import sqlite3
import subprocess
import time

NEVER = "2099-01-01 00:00:00"
SIGNED_IN = {"admin": "admin", "operator": "training_operator", "viewer": "user"}
WRITE_SCOPES = [
    "controller:read", "model-library:write", "planes:write", "training:write",
    "hostd:write", "knowledge:read", "knowledge:write", "knowledge:delete",
    "skills:write", "plane:access",
]
KEYS = {
    "reader-key": ["controller:read"],
    "writer-key": WRITE_SCOPES,
    "plane-key": ["plane:access"],
    "subject-key": ["plane:access", "subject:access"],
    "agents-key": ["agents:manage", "agents:invoke", "policies:read"],
}
NODE = "node-a"
NODE_TOKEN = NODE_PUBLIC_KEY = base64.b64encode(bytes(32)).decode()


def sha256(text):
    return hashlib.sha256(text.encode()).hexdigest()


def free_port():
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        return probe.getsockname()[1]


class ControllerFixture:
    """The binary is naim-control-server-fixture. For naim-cli, init_command is
    ("db", "init")."""

    def __init__(self, binary, work, init_command=("init-db",)):
        self.binary = Path(binary).resolve()
        self.init_command = init_command
        self.work = Path(work)
        self.database = self.work / "controller.sqlite"
        self.log_path = self.work / "controller.log"
        self.port = free_port()
        self.process = None
        self.log = None

    def __enter__(self):
        self._command(*self.init_command, "--db", str(self.database))
        self._seed_accounts()
        self.log = self.log_path.open("w")
        # setpriv: a test that is killed leaves no server on Linux.
        prefix = [] if os.name == "nt" else ["setpriv", "--pdeathsig", "KILL"]
        self.process = subprocess.Popen(
            [*prefix, str(self.binary), "serve", "--db", str(self.database),
             "--artifacts-root", str(self.work / "artifacts"),
             "--listen-host", "127.0.0.1", "--listen-port", str(self.port)],
            cwd=self.work, env=self._environment(), stdout=self.log, stderr=self.log)
        try:
            self._wait_until_ready()
            self._seed_node_session()
        except BaseException:
            self.__exit__()
            raise
        return self

    def __exit__(self, *_):
        if self.process and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=20)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait(timeout=5)
        if self.log:
            self.log.close()

    def _environment(self):
        # No NAIM_* value, home folder or token of the test host may change an
        # answer.
        env = {"PATH": os.environ.get("PATH", os.defpath), "HOME": str(self.work),
               "TMPDIR": str(self.work), "LANG": "C.UTF-8",
               "LD_LIBRARY_PATH": os.environ.get("LD_LIBRARY_PATH", "")}
        if os.name == "nt":
            env.update(SystemRoot=os.environ["SystemRoot"], ProgramData=os.environ["ProgramData"],
                       TEMP=str(self.work), TMP=str(self.work))
        return env

    def _command(self, *arguments):
        result = subprocess.run([str(self.binary), *arguments], cwd=self.work,
                                env=self._environment(), capture_output=True, text=True,
                                timeout=60)
        if result.returncode != 0:
            raise RuntimeError(f"{self.binary.name} {arguments[0]}: " + result.stderr)

    def _seed_accounts(self):
        with contextlib.closing(sqlite3.connect(self.database)) as store, store:
            for number, (name, role) in enumerate(SIGNED_IN.items(), start=1):
                store.execute("INSERT INTO users(id,username,role) VALUES(?,?,?)",
                              (number, name, role))
                # "<name>-spare" is a second session for the steps that end it.
                for token in (name, name + "-spare"):
                    store.execute(
                        "INSERT INTO auth_sessions(token_hash,user_id,session_kind,expires_at)"
                        " VALUES(?,?,'web',?)", (sha256("session-" + token), number, NEVER))
                # The CLI session belongs to an active key of the same account.
                key = store.execute(
                    "INSERT INTO user_ssh_keys(user_id,label,public_key,fingerprint)"
                    " VALUES(?,'fixture','unused',?)", (number, f"fixture-{number}"))
                store.execute(
                    "INSERT INTO auth_sessions(token_hash,user_id,session_kind,expires_at,ssh_key_id)"
                    " VALUES(?,?,'cli',?,?)",
                    (sha256(f"session-{name}-console"), number, NEVER, key.lastrowid))
            for name, scopes in KEYS.items():
                store.execute(
                    "INSERT INTO service_accounts(id,name,token_hash,scopes_json,expires_at)"
                    " VALUES(?,?,?,?,?)",
                    ("id-" + name, name, sha256("naim_key_" + name), json.dumps(scopes), NEVER))
            store.execute(
                "INSERT INTO registered_hosts(node_name,public_key_base64,onboarding_state,"
                "derived_role,session_state,session_token,session_expires_at,capabilities_json)"
                " VALUES(?,?,'completed','compute','disconnected','epoch-1',?,'{}')",
                (NODE, NODE_PUBLIC_KEY, NEVER))

    def _seed_node_session(self):
        # The first agent request makes the table of the node sessions.
        self.request("node", "POST", "/api/v1/hostd/session/heartbeat", "{}")
        with contextlib.closing(sqlite3.connect(self.database, timeout=10)) as store, store:
            store.execute(
                "INSERT INTO hostd_client_sessions(token,node_name,client_id,key_epoch,"
                "key_fingerprint,expires_at,active) VALUES(?,?,?,'epoch-1',?,?,1)",
                (NODE_TOKEN, NODE, "a" * 32,
                 hashlib.sha256(base64.b64decode(NODE_PUBLIC_KEY)).hexdigest(), NEVER))

    def _wait_until_ready(self):
        deadline = time.monotonic() + 60
        while time.monotonic() < deadline:
            if self.process.poll() is not None:
                raise RuntimeError("the controller stopped:\n" + self.log_path.read_text())
            try:
                if self.request("", "GET", "/health")[0] == 200:
                    return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("the controller did not start")

    @staticmethod
    def credentials(caller):
        if not caller:
            return {}
        if caller == "node":
            return {"X-Naim-Host-Session": NODE_TOKEN, "X-Naim-Host-Node": NODE}
        if caller.endswith("-key"):
            return {"Authorization": "Bearer naim_key_" + caller}
        if caller.endswith("-console"):
            return {"X-Naim-Session-Token": "session-" + caller}
        if caller.startswith("bearer:"):
            return {"Authorization": "Bearer " + caller.removeprefix("bearer:")}
        return {"Cookie": "naim.sid=session-" + caller}

    def request(self, caller, method, path, body="", headers=None, stream=False):
        """Returns the status, the content type and the body. A stream gives its
        first two frames."""
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=40)
        try:
            connection.request(method, path, body.encode() if body else None, {
                "Content-Type": "application/json", "Host": "naim.test",
                **self.credentials(caller), **(headers or {})})
            response = connection.getresponse()
            kind = response.getheader("Content-Type", "").split(";")[0]
            if stream and kind == "text/event-stream":
                return response.status, kind, self._frames(response, 2)
            return response.status, kind, response.read()
        finally:
            connection.close()

    @staticmethod
    def _frames(response, count):
        lines = []
        while count:
            line = response.readline()
            if not line:
                break
            lines.append(line)
            if line in (b"\n", b"\r\n"):
                count -= 1
        return b"".join(lines)

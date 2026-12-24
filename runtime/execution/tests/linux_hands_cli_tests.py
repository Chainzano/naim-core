"""Check the real foreground service and its CLI using private scratch data."""
import base64
import hashlib
import json
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time


def check(binary, launcher):
    with tempfile.TemporaryDirectory(prefix="naim-hands-cli-") as folder:
        root = Path(folder)
        work = root / "work"
        work.mkdir(mode=0o700)
        (work / "initial.txt").write_bytes(b"initial\r\n")
        grant = {"principal": "cli-owner", "grantId": "cli-retained-grant-0001",
                 "taskId": "cli-task", "sourceId": "cli-source-0001", "read": True, "write": True}

        def private_json(path, value):
            temporary = path.with_suffix(".new")
            fd = os.open(temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            with os.fdopen(fd, "w") as stream:
                json.dump(value, stream)
                stream.flush()
                os.fsync(stream.fileno())
            temporary.replace(path)

        authority = root / "grant.json"
        private_json(authority, grant)
        config = {"version": 1, "principal": grant["principal"], "grantId": grant["grantId"], "sourceId": "cli-source-0001",
                  "taskId": grant["taskId"], "privateState": str(root / "state"),
                  "workspace": str(work), "endpoint": str(root / "rpc"),
                  "headUid": os.geteuid(), "authorizationFile": str(authority),
                  "launcher": launcher, "access": "change", "runtimeLimitMs": 0,
                  "environment": {"PATH": "/usr/bin:/bin", "HOME": "/home/task"},
                  "runtime": [{"source": p, "destination": p} for p in
                              ("/usr", "/bin", "/sbin", "/lib", "/lib64", "/etc/ld.so.cache")
                              if Path(p).exists()]}
        configuration = root / "service.json"
        def binding_id(value):
            identity = ["naim.hands.binding.v1", value["principal"], value["taskId"],
                        value["grantId"], value["sourceId"]]
            return hashlib.sha256(json.dumps(identity, separators=(",", ":"),
                                             ensure_ascii=False).encode()).hexdigest()

        config["bindingId"] = binding_id(config)
        invalid = dict(config, bindingId="wrong-binding")
        private_json(configuration, invalid)
        rejected = subprocess.run([binary, "serve", str(configuration)],
                                  capture_output=True, text=True, timeout=6)
        assert rejected.returncode != 0 and not Path(config["endpoint"]).exists(), \
            "A service with another grant binding opened an execution endpoint"
        private_json(configuration, config)

        def call(operation, value, deadline=3000, success=True):
            result = subprocess.run([binary, "call", config["endpoint"], config["bindingId"], operation, str(deadline)],
                                    input=json.dumps(value), text=True, capture_output=True,
                                    timeout=deadline / 1000 + 5)
            if success:
                if result.returncode:
                    raise AssertionError(f"{operation} failed: {result.stderr[-4000:]}")
                return json.loads(result.stdout)
            if result.returncode == 0:
                raise AssertionError(f"{operation} unexpectedly succeeded")

        def start_service(errors):
            process = subprocess.Popen([binary, "serve", str(configuration)],
                                       stdout=subprocess.DEVNULL, stderr=errors)
            until = time.monotonic() + 6
            while time.monotonic() < until and process.poll() is None:
                try:
                    call("scope_state", {}, 1000)
                    return process
                except AssertionError:
                    time.sleep(0.03)
            process.terminate()
            process.wait(timeout=5)
            errors.seek(0)
            raise AssertionError("Service did not become ready: " + errors.read().decode()[-4000:])

        with tempfile.TemporaryFile() as errors:
            process = start_service(errors)
            try:
                source = call("file_read", {"path": "initial.txt"})["file"]
                exact = "Привет\r\n".encode()
                saved = call("file_save", {"path": "initial.txt", "operationId": "cli-file-save-0001",
                                          "expectedRevision": source["revision"], "exists": True,
                                          "contentBase64": base64.b64encode(exact).decode()})
                assert saved["effect"] == "applied" and (work / "initial.txt").read_bytes() == exact
                command = {"operationId": "cli-interactive-command-0001", "taskId": grant["taskId"],
                           "executable": "/bin/sh", "arguments": ["-c", "read value; printf '%s' \"$value\" > /workspace/input.txt"],
                           "directory": ".", "terminal": False, "rows": 24, "columns": 80}
                session = call("process_start", command)["session"]["sessionId"]
                assert call("process_wait", {"sessionId": session, "timeoutMs": 10})["waitTimedOut"]
                call("process_write", {"sessionId": session, "operationId": "cli-input-write-0001",
                                       "contentBase64": base64.b64encode(b"native-input\n").decode(), "timeoutMs": 1000})
                assert call("process_wait", {"sessionId": session, "timeoutMs": 2000})["session"]["exitCode"] == 0
                assert (work / "input.txt").read_bytes() == b"native-input"
                terminal_command = dict(command, operationId="cli-ordered-terminal-0001", terminal=True,
                                        arguments=["-c", "read first; read second; printf '%s|%s' \"$first\" \"$second\" > /workspace/ordered.txt"])
                terminal = call("process_start", terminal_command)["session"]["sessionId"]
                assert call("process_input_cursor", {"sessionId": terminal})["inputCursor"]["sequence"] == 0
                ordered = {"sessionId": terminal, "sequence": 1,
                           "input": {"type": "paste", "codepoints": list(b"first\n")}, "timeoutMs": 1000}
                receipt = call("process_terminal_ordered_input", ordered)["input"]
                assert receipt["finished"] and call("process_terminal_ordered_input", ordered)["input"] == receipt
                ordered["sequence"] = 2
                ordered["input"]["codepoints"] = list(b"second\n")
                call("process_terminal_ordered_input", ordered)
                assert call("process_wait", {"sessionId": terminal, "timeoutMs": 2000})["session"]["exitCode"] == 0
                assert (work / "ordered.txt").read_bytes() == b"first|second", "A repeated terminal input reached stdin twice"
                process.send_signal(signal.SIGTERM)
                assert process.wait(timeout=5) == 0
                assert not (root / "state/stopped").exists(), "Service shutdown cancelled the retained task grant"
                process = start_service(errors)
                assert not call("scope_state", {})["stopped"]
                command["operationId"] = "cli-revocation-command-0001"
                command["arguments"] = ["-c", "sleep 2; printf bad > /workspace/revoked-effect"]
                revoked_session = call("process_start", command)["session"]["sessionId"]
                grant["write"] = False
                private_json(authority, grant)
                until = time.monotonic() + 1.5
                while time.monotonic() < until and not (root / "state/stopped").exists():
                    time.sleep(0.03)
                assert (root / "state/stopped").exists(), "Grant revocation did not close admission"
                call("process_start", command, success=False)
                observed = call("process_wait", {"sessionId": revoked_session, "timeoutMs": 2000})
                assert observed["session"]["exited"]
                assert not (work / "revoked-effect").exists(), "A revoked process continued its delayed effect"
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=5)
            # A separate background owner must outlive the bootstrap process.
            config["privateState"] = str(root / "background-state")
            config["taskId"] = grant["taskId"] = "cli-background-task"
            config["grantId"] = grant["grantId"] = "cli-background-grant-0001"
            config["bindingId"] = binding_id(config)
            private_json(configuration, config)
            grant["write"] = True
            private_json(authority, grant)
            bootstrap = subprocess.run([binary, "daemon", str(configuration)],
                                       capture_output=True, text=True, timeout=6)
            assert bootstrap.returncode == 0, bootstrap.stderr[-4000:]
            try:
                until = time.monotonic() + 6
                startup_file = configuration.with_name(configuration.name + ".startup.json")
                while True:
                    startup = json.loads(startup_file.read_text())
                    try:
                        assert startup["state"] == "ready", startup
                        assert startup["bindingId"] == config["bindingId"]
                        assert call("scope_state", {}, 1000)["sourceId"] == grant["sourceId"]
                        break
                    except AssertionError:
                        if startup["state"] == "failed" or time.monotonic() >= until:
                            raise
                        time.sleep(0.03)
                assert call("file_read", {"path": "initial.txt"})["file"]["exists"]
                background_command = dict(terminal_command, taskId=grant["taskId"],
                    operationId="cli-background-terminal-0001",
                    arguments=["-c", "test -t 0 && printf background > /workspace/background.txt"])
                background_session = call("process_start", background_command)["session"]["sessionId"]
                assert call("process_wait", {"sessionId": background_session, "timeoutMs": 2000})["session"]["exitCode"] == 0
                assert (work / "background.txt").read_bytes() == b"background"
            finally:
                grant["read"] = False
                private_json(authority, grant)
                until = time.monotonic() + 6
                while time.monotonic() < until:
                    state = json.loads(configuration.with_name(configuration.name + ".startup.json").read_text())["state"]
                    if not Path(config["endpoint"]).exists() and state in ("stopped", "failed"):
                        break
                    time.sleep(0.03)
                assert not Path(config["endpoint"]).exists() and state == "stopped", \
                    "A revoked background owner did not finish its shutdown"
            print("Linux Hands executable: exact files, ordered PTY, restart, revocation and background owner PASS")


if __name__ == "__main__":
    check(sys.argv[1], sys.argv[2])

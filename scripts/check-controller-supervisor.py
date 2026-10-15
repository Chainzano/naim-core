#!/usr/bin/env python3
"""Check one supervised controller with two IPv4 listeners on Linux."""
import argparse
import json
import os
import signal
import socket
import subprocess
import tempfile
import time
import urllib.request
from pathlib import Path


def free_port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def wait_for(check, message):
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        if check():
            return
        time.sleep(.1)
    raise AssertionError(message)


def check_case(build, primary, internal):
    opener = urllib.request.build_opener(urllib.request.ProxyHandler({}))
    port, skills_port = free_port(), free_port()
    while skills_port == port:
        skills_port = free_port()
    with tempfile.TemporaryDirectory(prefix="naim-controller-supervisor-") as temporary:
        root = Path(temporary)
        config = root / "config.toml"
        config.write_text("")
        command = [str(build / "naim-node"), "run", "controller", "--foreground",
                   "--without-hostd", "--without-web-ui", "--compose-mode", "skip",
                   "--db", str(root / "controller.sqlite"), "--artifacts-root", str(root / "artifacts"),
                   "--runtime-root", str(root / "runtime"), "--state-root", str(root / "hostd-state"),
                   "--listen-host", primary, "--internal-listen-host", internal,
                   "--listen-port", str(port), "--skills-factory-listen-port", str(skills_port)]
        with (root / "output.log").open("w+") as output:
            process = subprocess.Popen(command, env={**os.environ, "NAIM_CONFIG": str(config)},
                                       stdout=output, stderr=subprocess.STDOUT, start_new_session=True)
            children = []
            def healthy(host):
                if process.poll() is not None:
                    return False
                try:
                    with opener.open(f"http://{host}:{port}/health", timeout=.5) as response:
                        return response.status == 200 and bool(json.load(response))
                except (OSError, ValueError):
                    return False
            try:
                for host in {"127.0.0.1", internal}:
                    wait_for(lambda: healthy(host), f"listener not ready: {host}")
                children = [int(value) for value in Path(f"/proc/{process.pid}/task/{process.pid}/children").read_text().split()]
                commands = {pid: Path(f"/proc/{pid}/cmdline").read_bytes().split(b"\0") for pid in children}
                controllers = [pid for pid, args in commands.items() if b"serve" in args]
                factories = [pid for pid, args in commands.items() if b"serve-skills-factory" in args]
                assert len(controllers) == 1, commands
                assert len(factories) == 1, commands
                # A required child's exit must end the supervisor and stop its sibling.
                os.kill(controllers[0], signal.SIGTERM)
                assert process.wait(timeout=15) == 0
                def gone():
                    for pid in children:
                        status = Path(f"/proc/{pid}/stat")
                        if status.exists() and status.read_text().split()[2] != "Z":
                            return False
                    return True
                wait_for(gone, "supervisor left a child running")
                for host in {"127.0.0.1", internal}:
                    with socket.socket() as listener:
                        listener.bind((host, port))
                print(f"ok: {primary} + {internal}: one controller, both listeners, child exit cleanup")
            except Exception:
                output.seek(0)
                print(output.read())
                raise
            finally:
                if process.poll() is None:
                    os.killpg(process.pid, signal.SIGTERM)
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.wait(timeout=5)
                for pid in children:
                    try:
                        os.kill(pid, signal.SIGTERM)
                    except ProcessLookupError:
                        pass


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--build-dir", type=Path, required=True)
    args = parser.parse_args()
    for primary, internal in [("127.0.0.1", "127.0.0.2"), ("127.0.0.1", "127.0.0.1"), ("0.0.0.0", "127.0.0.2")]:
        check_case(args.build_dir.resolve(), primary, internal)


if __name__ == "__main__":
    main()

"""Check the standalone CUDA worker lifecycle with a local engine fixture."""

from contextlib import contextmanager
import http.client
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time
import uuid

ENGINE = r'''
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import signal
import sys

args = sys.argv[1:]
def argument(name):
    return args[args.index(name) + 1]

root = Path(argument("--model")).parent
(root / "invocation.json").write_text(json.dumps({
    "args": args,
    "cuda_visible_devices": os.environ["CUDA_VISIBLE_DEVICES"],
    "pid": os.getpid(),
}))
signal.signal(signal.SIGTERM, signal.SIG_IGN)

class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        print("synthetic private request", flush=True)
        self.send_response(200 if self.path == "/health" and (root / "healthy").is_file() else 503)
        self.end_headers()
        if self.path == "/health":
            self.wfile.write(b'{"status":"ok"}')

    def do_POST(self):
        request = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        assert self.path == "/v1/chat/completions"
        assert request["model"] == argument("--alias") and request["stream"] is True
        print("synthetic private request", flush=True)
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.end_headers()
        self.wfile.write(b'data: {"choices":[{"delta":{"content":"OK"}}]}\n\ndata: [DONE]\n\n')

HTTPServer((argument("--host"), int(argument("--port"))), Handler).serve_forever()
'''


def wait_until(check, timeout=8):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if result := check():
            return result
        time.sleep(0.05)
    raise AssertionError("timed out waiting for the worker condition")


def read_json(path):
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (FileNotFoundError, json.JSONDecodeError):
        return {}


def port_available(port):
    with socket.socket() as listener:
        listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            listener.bind(("127.0.0.1", port))
            return True
        except OSError:
            return False


def fixture(root, job_plane=False, port=None):
    root.mkdir()
    if port is None:
        for _ in range(10):
            with socket.socket() as listener, socket.socket() as next_listener:
                listener.bind(("127.0.0.1", 0))
                port = listener.getsockname()[1]
                if job_plane:
                    try:
                        next_listener.bind(("127.0.0.1", port + 1))
                    except OSError:
                        continue
                break
        else:
            raise AssertionError("no consecutive fixture ports available")
    model = root / "example.gguf"
    model.touch()
    engine = root / "llama-server"
    engine.write_text(f"#!{sys.executable}\n" + ENGINE, encoding="utf-8")
    engine.chmod(0o700)
    env = {
        "NAIM_CONTROL_ROOT": "",
        "NAIM_DISTRIBUTED_BACKEND": "local",
        "NAIM_GPU_DEVICE": "GPU-12345678-9abc-4def-8abc-123456789abc",
        "NAIM_LLAMA_SERVER_BIN": str(engine),
        "NAIM_PRIVATE_DISK_PATH": str(root),
        "NAIM_WORKER_BOOT_MODE": "llama-local",
        "NAIM_WORKER_CTX_SIZE": "4096",
        "NAIM_WORKER_GRACEFUL_STOP_TIMEOUT_SEC": "1",
        "NAIM_WORKER_HTTP_PORT": str(port),
        "NAIM_WORKER_MODEL_ALIAS": "test-model",
        "NAIM_WORKER_MODEL_PATH": str(model),
        "NAIM_WORKER_READY_PATH": str(root / "ready"),
    }
    return port, env


@contextmanager
def worker(binary, env):
    process = subprocess.Popen(
        [binary], env={**os.environ, **env}, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT, text=True,
    )
    try:
        yield process
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.communicate(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.communicate()


def check_lifecycle(binary, root, shutdown):
    port, env = fixture(root)
    status_path = root / "worker-runtime-status.json"
    ready_path = root / "ready"
    health_path = root / "healthy"
    with worker(binary, env) as process:
        invocation = wait_until(lambda: read_json(root / "invocation.json"))
        args = invocation["args"]
        assert args[args.index("--host") + 1] == "127.0.0.1", args
        assert args[args.index("--alias") + 1] == "test-model", args
        assert args[args.index("--device") + 1] == "CUDA0", args
        assert args[args.index("--parallel") + 1] == "1", args
        assert args[args.index("--ctx-size") + 1] == "4096", args
        assert invocation["cuda_visible_devices"] == env["NAIM_GPU_DEVICE"], invocation
        assert read_json(status_path)["runtime_phase"] == "starting"
        assert not ready_path.exists()
        health_path.touch()
        wait_until(lambda: read_json(status_path).get("ready"))
        status = read_json(status_path)
        assert ready_path.is_file()
        assert status["runtime_backend"] == "llama-local", status
        assert status["engine_pid"] == invocation["pid"], status
        if shutdown == "stop":
            process.terminate()
            expected_code, expected_phase = 0, "stopped"
        elif shutdown == "engine-exit":
            os.kill(invocation["pid"], signal.SIGKILL)
            expected_code, expected_phase = 1, "failed"
        else:
            health_path.unlink()
            expected_code, expected_phase = 1, "failed"
        output, _ = process.communicate(timeout=12)
        assert process.returncode == expected_code, output
        assert "synthetic private request" not in output, output
        assert read_json(status_path)["runtime_phase"] == expected_phase, output
        assert not ready_path.exists()
        assert port_available(port), invocation


def check_rejected(binary, root, failure):
    port, env = fixture(root)
    if failure == "control":
        env["NAIM_CONTROL_ROOT"] = str(root)
    elif failure == "file":
        env["NAIM_WORKER_MODEL_PATH"] = str(root / "missing.gguf")
    with socket.socket() as listener:
        if failure == "port":
            listener.bind(("127.0.0.1", port))
            listener.listen()
        with worker(binary, env) as process:
            output, _ = process.communicate(timeout=8)
            assert process.returncode == 1, output
            assert read_json(root / "worker-runtime-status.json")["runtime_phase"] == "failed"
            assert not (root / "invocation.json").exists()


def check_order(binary, root, failure, port=None):
    port, env = fixture(root, job_plane=True, port=port)
    job_id = "rc-" + uuid.uuid4().hex
    if failure == 3:
        job_id = "rc-INVALID"
    tmpfs = "/dev/shm" if sys.platform == "linux" else None
    with tempfile.TemporaryDirectory(prefix="naim-order-", dir=tmpfs) as directory:
        job_dir = Path(directory)
        status_path = job_dir / "worker-runtime-status.json"
        journal_path = job_dir / "plane-events.log"
        env.update({
            "NAIM_JOB_PLANE": job_id,
            "NAIM_PRIVATE_DISK_PATH": str(job_dir),
            "NAIM_WORKER_READY_PATH": str(job_dir / "ready"),
            "NAIM_WORKER_RUNTIME_STATUS_PATH": str(status_path),
        })
        if failure == 2:
            env["NAIM_WORKER_MODEL_PATH"] = str(root / "missing.gguf")
        with worker(binary, env) as process:
            if failure == 3:
                output, _ = process.communicate(timeout=6)
                assert process.returncode == 1, output
                assert not journal_path.exists()
                return
            if failure == 2:
                output, _ = process.communicate(timeout=6)
                assert process.returncode == 1, output
                assert journal_path.read_text().splitlines() == ["applying", "stopped", "deleted"]
                return
            invocation = wait_until(lambda: read_json(root / "invocation.json"))
            args = invocation["args"]
            assert args[args.index("--port") + 1] == str(port + 1), args
            assert journal_path.read_text().splitlines() == ["applying"]
            assert read_json(status_path)["plane_name"] == job_id
            (root / "healthy").touch()
            wait_until(lambda: read_json(status_path).get("ready"))
            assert journal_path.read_text().splitlines() == ["applying", "running"]
            request = json.dumps({
                "model": "test-model", "stream": True, "max_tokens": 8,
                "messages": [{"role": "user", "content": "Reply OK"}],
            }).encode()
            with open_http(port) as http:
                http.request("POST", "/v1/chat/completions", request,
                             headers={"Content-Type": "application/json"})
                response = http.getresponse()
                assert response.status == 200 and b"data: [DONE]" in response.read()
                http.request("POST", "/v1/chat/completions", request,
                             headers={"Content-Type": "application/json"})
                response = http.getresponse()
                assert response.status == 409
                response.read()
            if failure == 1:
                os.kill(invocation["pid"], signal.SIGKILL)
                expected_code, expected_phase = 1, "failed"
            else:
                process.terminate()
                expected_code, expected_phase = 0, "stopped"
            output, _ = process.communicate(timeout=8)
            assert process.returncode == expected_code, output
            assert "synthetic private request" not in output, output
            assert read_json(status_path)["runtime_phase"] == expected_phase, output
            assert journal_path.read_text().splitlines() == ["applying", "running", "stopped", "deleted"]
            assert port_available(port), f"gateway port {port} is still in use"
            assert port_available(port + 1), f"engine port {port + 1} is still in use"
            assert not list(job_dir.glob("*.db*"))
    return port


@contextmanager
def open_http(port):
    connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    try:
        yield connection
    finally:
        connection.close()


def check_worker_killed(binary, root):
    port, env = fixture(root)
    with worker(binary, env) as process:
        (root / "healthy").touch()
        wait_until(lambda: read_json(root / "worker-runtime-status.json").get("ready"))
        process.kill()
        process.communicate(timeout=5)
        wait_until(lambda: port_available(port))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="naim-local-engine-") as directory:
        root = Path(directory)
        for shutdown in ("stop", "engine-exit", "unhealthy"):
            check_lifecycle(sys.argv[1], root / shutdown, shutdown)
            print(f"PASS {shutdown}", flush=True)
        for failure in ("port", "control", "file"):
            check_rejected(sys.argv[1], root / failure, failure)
            print(f"PASS reject {failure}", flush=True)
        job_port = int(os.environ["NAIM_TEST_JOB_PORT"]) if "NAIM_TEST_JOB_PORT" in os.environ else None
        job_port = check_order(sys.argv[1], root / "complete", 0, job_port)
        print("PASS job complete", flush=True)
        check_order(sys.argv[1], root / "reused-ports", 0, job_port)
        print("PASS job restart on the same ports", flush=True)
        for failure, name in enumerate(("engine-crash", "missing-model", "invalid-id"), start=1):
            check_order(sys.argv[1], root / name, failure)
            print(f"PASS job {name}", flush=True)
        if sys.platform == "linux":
            check_worker_killed(sys.argv[1], root / "worker-killed")
            print("PASS worker-killed", flush=True)

"""Verify the benchmark's upload contract with an isolated loopback peer."""
import json
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile


def main(binary):
    with tempfile.TemporaryDirectory(prefix="batch-benchmark-") as directory:
        root = Path(directory)
        with socket.socket() as sock:
            sock.bind(("127.0.0.1", 0))
            port = sock.getsockname()[1]
        config = root / "config.json"
        config.write_text(json.dumps({
            "root": directory,
            "fixture_token": secrets.token_hex(24),
            "bind": "127.0.0.1",
            "port": str(port),
            "discovery_port": str(port),
            "endpoint": f"http://127.0.0.1:{port}",
            "batch_only": True,
        }))
        with subprocess.Popen([binary, "server", config], stdout=subprocess.PIPE,
                              text=True) as peer:
            try:
                if peer.stdout.readline().strip() != "ready":
                    raise RuntimeError("The benchmark peer did not start")
                subprocess.run([binary, "client", config], check=True, timeout=100)
                result = json.loads((root / "result.json").read_text())
                if not 0 < result["chunk_body_bytes"] < result["archive_bytes"]:
                    raise RuntimeError("The repeated fixture did not use compression")
                if "speedup" in result or "single_seconds" in result:
                    raise RuntimeError("Batch-only runs cannot report single-file timings")
                folders = list((root / "storage/training/artifacts/v2").glob("*/payload/batch"))
                if len(folders) != 1 or len(list(folders[0].iterdir())) != 10000:
                    raise RuntimeError("The peer did not publish the complete batch")
                for index in ("0", "4095", "4096", "8192", "9999"):
                    if (folders[0] / index).read_bytes() != (root / "source" / index).read_bytes():
                        raise RuntimeError(f"Incorrect payload for file {index}")
            finally:
                (root / "stop").touch()
                try:
                    peer.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    peer.kill()
                    raise
            if peer.returncode:
                raise RuntimeError("The benchmark peer did not shut down cleanly")


if __name__ == "__main__":
    main(sys.argv[1])

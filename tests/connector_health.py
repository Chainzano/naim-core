"""Check a real loopback request through the Windows socket adapter."""

from http.client import HTTPConnection
import json
import os
import socket
import subprocess
import sys
import time


def main():
    host = "127.0.0.1"
    with socket.socket() as listener:
        listener.bind((host, 0))
        port = listener.getsockname()[1]
    env = {key: value for key, value in os.environ.items()
           if not key.upper().startswith("NAIM_")}
    with subprocess.Popen([sys.argv[1], "--listen-host", host, "--listen-port", str(port)],
                          env=env) as server:
        try:
            deadline = time.monotonic() + 10
            while server.poll() is None and time.monotonic() < deadline:
                client = HTTPConnection(host, port, timeout=3)
                try:
                    client.request("GET", "/health")
                    response = client.getresponse()
                    if response.status != 200 or json.load(response) != {"ready": True}:
                        raise RuntimeError("Unexpected connector health response")
                    return
                except ConnectionRefusedError:
                    time.sleep(0.1)
                finally:
                    client.close()
            raise RuntimeError("Connector did not start")
        finally:
            if server.poll() is None:
                server.terminate()


if __name__ == "__main__":
    main()

"""Real buffered HTTP framing controls. All data remains on loopback."""
import hashlib
import json
import socket
import subprocess
import sys
import threading
import time


def probe(response, body=None):
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(5)
        errors = []
        def send():
            try:
                peer, _ = server.accept()
                with peer:
                    peer.settimeout(5)
                    request = b""
                    while b"\r\n\r\n" not in request:
                        request += peer.recv(4096)
                    peer.sendall(response)
            except Exception as error:
                errors.append(type(error).__name__)
        worker = threading.Thread(target=send)
        worker.start()
        try:
            result = subprocess.run([sys.argv[1], "http://127.0.0.1:" + str(server.getsockname()[1])],
                                    capture_output=True, text=True, timeout=10)
        finally:
            worker.join(timeout=6)
            assert not worker.is_alive() and not errors, "Synthetic peer did not stop"
        value = json.loads(result.stdout)
        if body is None:
            assert result.returncode == 1, "Invalid complete response was accepted"
        else:
            assert result.returncode == 0 and value["status"] == 200
            assert value["body_size"] == len(body) and value["body_hash"] == hashlib.sha256(body).hexdigest()
            assert "transfer-encoding" not in value["headers"]
            assert "trailer" not in value["headers"]
        return value


def chunked(body, extra=b""):
    return (b"HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nTransfer-Encoding: chunked\r\n" +
            extra + b"\r\n" + format(len(body), "x").encode() + b"\r\n" + body + b"\r\n0\r\n\r\n")


def skills_deadline():
    with socket.socket() as server:
        server.bind(("127.0.0.1", 0))
        server.listen(1)
        server.settimeout(3)
        release = threading.Event()
        errors = []

        def peer():
            try:
                connection, _ = server.accept()
                with connection:
                    connection.settimeout(3)
                    request = b""
                    while b"\r\n\r\n" not in request:
                        part = connection.recv(4096)
                        if not part:
                            raise RuntimeError("Peer closed before its request")
                        request += part
                    release.wait(1.2)
                    try:
                        connection.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nOK")
                    except (BrokenPipeError, ConnectionResetError):
                        pass  # The configured timeout can close this peer.
            except Exception as error:
                errors.append(type(error).__name__)

        worker = threading.Thread(target=peer)
        worker.start()
        started = time.monotonic()
        try:
            result = subprocess.run([sys.argv[1], "http://127.0.0.1:" + str(server.getsockname()[1]),
                                     "skills-timeout"], capture_output=True, text=True, timeout=4)
        finally:
            release.set()
            worker.join(timeout=4)
        assert not worker.is_alive() and not errors, errors
        assert result.returncode == 1, "Direct Skills request ignored its configured timeout"
        assert time.monotonic() - started < 1, "Direct Skills request waited for its stalled peer"

pcm = b"\x00\xff\x01\x80"
probe(b"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\n" + pcm, pcm)
probe(chunked(pcm), pcm)
body = json.dumps({"text": "Synthetic 日本"}, ensure_ascii=False).encode()
probe(chunked(body), body)
probe(chunked(b"x" * (8 * 1024 * 1024 + 1)), b"x" * (8 * 1024 * 1024 + 1))
probe(chunked(pcm, b"X-Synthetic-Padding: " + b"x" * 9000 + b"\r\n"), pcm)
probe(chunked(pcm).replace(b"\r\n4\r\n", b"\r\nwrong\r\n"))
probe(chunked(pcm)[:-7])
probe(chunked(pcm).replace(b"0\r\n\r\n", b""))
probe(chunked(pcm, b"x-naim-context-mode: provided_only\r\nx-naim-context-mode: provided_only\r\n"))
trailers = chunked(pcm, b"Trailer: x-naim-context-mode, Content-Type\r\n").replace(
    b"0\r\n\r\n", b"0\r\nx-naim-context-mode: provided_only\r\nContent-Type: text/plain\r\n\r\n")
value = probe(trailers, pcm)
assert "x-naim-context-mode" not in value["headers"], "Trailer supplied missing initial authority"
assert value["headers"]["content-type"] == "application/octet-stream"
probe(trailers.replace(b"Transfer-Encoding: chunked\r\n", b"Transfer-Encoding: chunked\r\nx-naim-context-mode: provided_only\r\n"))
probe(trailers.replace(b"Trailer: x-naim-context-mode, Content-Type", b"Trailer: unrelated").replace(
    b"Transfer-Encoding: chunked\r\n", b"Transfer-Encoding: chunked\r\nx-naim-context-mode: provided_only\r\n"))
skills_deadline()
print(json.dumps({"controls": 13, "passed": True, "models": 0}))

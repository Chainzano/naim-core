"""Bounded public GET transport. Each redirect resolves and pins a new address."""

from __future__ import annotations

import http.client
import json
import os
from pathlib import Path
import selectors
import subprocess
import sys
import socket
import ssl
import threading
import time
from dataclasses import dataclass
from urllib.parse import urljoin, urlsplit

from policy import Denied, public_url, resolve_public

# A busy or restarting public service: one more request after a short pause.
RETRYABLE_STATUSES = frozenset({429, 500, 502, 503, 504})
RETRY_PAUSE_SECONDS = 0.5


@dataclass(frozen=True)
class Document:
    url: str
    content_type: str
    body: bytes


class PinnedReader:
    def __init__(self, *, max_bytes=4 * 1024 * 1024, timeout=20,
                 resolver=socket.getaddrinfo, connect=socket.socket, redirects=True,
                 tls=None):
        self.max_bytes = max_bytes
        self.redirects = redirects
        self.timeout = timeout
        self.resolver = resolver
        self.connect = connect
        # The default client context: certificate and host name checks. A
        # worker makes it before its gate, so the read does not wait for the
        # load of the CA certificates.
        self.tls = tls or ssl.create_default_context()

    def get(self, url: str) -> Document:
        deadline = time.monotonic() + self.timeout
        retried = False
        for hop in range(6):
            url, host, port = public_url(url)
            answers = resolve_public(host, port, self.resolver)
            if hop == 5:
                raise Denied("redirect_limit")
            last_error = None
            for family, kind, protocol, _, address in answers:
                raw = None
                connection = None
                try:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise TimeoutError("outbound deadline")
                    # Do not use create_connection(host): that would resolve
                    # again after validation. No environment proxy is read.
                    raw = self.connect(family, kind, protocol)
                    raw.settimeout(remaining)
                    raw.connect(address)
                    if urlsplit(url).scheme == "https":
                        raw = self.tls.wrap_socket(raw, server_hostname=host)
                    connection = http.client.HTTPConnection(host, port, timeout=remaining)
                    connection.sock = raw
                    path = urlsplit(url).path or "/"
                    if urlsplit(url).query:
                        path += "?" + urlsplit(url).query
                    connection.request("GET", path, headers={
                        "User-Agent": "NAIM-PublicReader/1.0", "Accept": "*/*",
                        "Accept-Encoding": "identity", "Connection": "close"})
                    response = connection.getresponse()
                    if response.status in {301, 302, 303, 307, 308}:
                        # A skill grant names exact URLs: a redirect is not one.
                        if not self.redirects:
                            raise Denied("redirect_refused")
                        location = response.getheader("Location")
                        if not location:
                            raise Denied("redirect_without_location")
                        url = urljoin(url, location)
                        # Do not send one byte to a redirect target before its
                        # next-hop URL and all DNS answers pass policy.
                        public_url(url)
                        if connection.port == 443 and urlsplit(url).scheme != "https":
                            raise Denied("tls_downgrade")
                        break
                    if not 200 <= response.status < 300:
                        # The retry resolves and checks the same URL again.
                        if (response.status in RETRYABLE_STATUSES and not retried and
                                deadline - time.monotonic() > 2 * RETRY_PAUSE_SECONDS):
                            retried = True
                            time.sleep(RETRY_PAUSE_SECONDS)
                            break
                        raise Denied("upstream_status")
                    if response.getheader("Content-Encoding", "identity").lower() != "identity":
                        raise Denied("encoded_response")
                    size = response.getheader("Content-Length")
                    if size is not None and (not size.isdecimal() or int(size) > self.max_bytes):
                        raise Denied("response_too_large")
                    body = response.read(self.max_bytes + 1)
                    if len(body) > self.max_bytes:
                        raise Denied("response_too_large")
                    return Document(url, response.getheader("Content-Type", "application/octet-stream"), body)
                except (OSError, http.client.HTTPException) as failure:
                    last_error = failure
                finally:
                    if connection is not None:
                        connection.close()
                    elif raw is not None:
                        raw.close()
            else:
                raise Denied("upstream_unavailable") from last_error
        raise Denied("redirect_limit")


class PublicReader:
    """Run DNS and HTTP in a disposable, bounded child process.

    An idle socket timeout cannot bound a slow drip or a blocked OS resolver.
    The parent owns an absolute deadline and always kills and reaps its child.
    No background resolver threads survive a timed-out operation. The server
    has at most 16 admitted requests. A web search reads its 3 fixed providers
    in parallel, so there are at most 48 reader children.

    With `warm=N` up to N workers start before their request: the start of
    Python, the imports and the load of the CA certificates take about 60 ms
    of each read. A warm worker waits at its gate and does no DNS or network
    work before it. Each worker still serves one read only, then the parent
    kills and reaps it.
    """

    def __init__(self, *, max_bytes=4 * 1024 * 1024, timeout=20, warm=0, _worker_command=None):
        self.max_bytes = max_bytes
        self.timeout = timeout
        self.warm = warm
        self._worker_command = _worker_command or [sys.executable, "-I", str(Path(__file__).with_name("transport_worker.py"))]
        self._idle: list[tuple[subprocess.Popen, int]] = []
        self._closed = False
        self._idle_lock = threading.Lock()
        # One fill at a time, so the idle workers do not grow above `warm`.
        self._fill_lock = threading.Lock()

    def _spawn(self) -> tuple[subprocess.Popen, int]:
        """Start one worker. It waits at its gate; return it and the gate."""
        # Children inherit neither ambient credentials/proxy settings nor other FDs.
        gate_read, gate_write = os.pipe()
        try:
            process = subprocess.Popen(self._worker_command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                       stderr=subprocess.DEVNULL, close_fds=True, start_new_session=True,
                                       pass_fds=(gate_read,),
                                       env={"PATH": "/usr/bin:/bin", "PYTHONDONTWRITEBYTECODE": "1",
                                            "NAIM_READER_GATE_FD": str(gate_read)})
        except BaseException:
            os.close(gate_write)
            raise
        finally:
            os.close(gate_read)
        return process, gate_write

    @staticmethod
    def _stop(process: subprocess.Popen, gate_write: int) -> None:
        # A closed gate without "1" makes a waiting worker end before DNS.
        os.close(gate_write)
        if process.poll() is None:
            process.kill()
        process.communicate()

    def prestart(self) -> None:
        """Start workers until `warm` of them wait at their gates."""
        with self._fill_lock:
            while True:
                with self._idle_lock:
                    if self._closed or len(self._idle) >= self.warm:
                        return
                worker = self._spawn()
                with self._idle_lock:
                    if not self._closed:
                        self._idle.append(worker)
                        continue
                self._stop(*worker)
                return

    def idle(self) -> int:
        """The number of workers that wait at their gates."""
        with self._idle_lock:
            return len(self._idle)

    def close(self) -> None:
        """Stop the waiting workers and start no more; later reads start cold."""
        with self._idle_lock:
            self._closed = True
            idle, self._idle = self._idle, []
        for process, gate_write in idle:
            self._stop(process, gate_write)

    def refill_later(self) -> None:
        """Start the missing workers in a background thread."""
        if self.warm > 0:
            threading.Thread(target=self._refill, daemon=True).start()

    def _refill(self) -> None:
        try:
            self.prestart()
        except Exception:  # The next read starts its worker itself.
            pass

    def _take(self) -> tuple[subprocess.Popen, int] | None:
        while True:
            with self._idle_lock:
                if not self._idle:
                    return None
                process, gate_write = self._idle.pop(0)
            if process.poll() is None:
                return process, gate_write
            self._stop(process, gate_write)

    def get(self, url: str, control=None, redirects=True) -> Document:
        public_url(url)
        deadline = time.monotonic() + self.timeout
        request = json.dumps({"url": url, "max_bytes": self.max_bytes, "timeout": self.timeout,
                              "redirects": redirects is True}, ensure_ascii=False).encode()
        process, gate_write = self._take() or self._spawn()
        unregister = None
        data = bytearray()
        try:
            # Start the next worker while this read runs.
            self.refill_later()
            # The installed worker cannot start DNS until its process handle
            # has been registered for synchronous cancellation by the broker.
            if control is not None:
                unregister = control(process)
            os.write(gate_write, b"1")
            os.close(gate_write)
            gate_write = -1
            # stdin is a fixed small request, not a streamed user payload. The
            # worker reads it after the gate, so the write cannot block.
            try:
                process.stdin.write(request)
                process.stdin.close()
            except OSError:
                pass  # The worker ended; its empty answer is refused below.
            os.set_blocking(process.stdout.fileno(), False)
            with selectors.DefaultSelector() as selector:
                selector.register(process.stdout, selectors.EVENT_READ)
                while True:
                    remaining = deadline - time.monotonic()
                    if remaining <= 0:
                        raise Denied("outbound_deadline")
                    if not selector.select(remaining):
                        raise Denied("outbound_deadline")
                    chunk = os.read(process.stdout.fileno(), 65536)
                    if not chunk:
                        break
                    data.extend(chunk)
                    if len(data) > self.max_bytes + 16384:
                        raise Denied("response_too_large")
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise Denied("outbound_deadline")
            try:
                status = process.wait(timeout=remaining)
            except subprocess.TimeoutExpired as failure:
                raise Denied("outbound_deadline") from failure
            header, separator, body = data.partition(b"\n")
            if not separator or len(header) > 16384:
                raise Denied("invalid_reader_response")
            try:
                metadata = json.loads(header)
            except (ValueError, UnicodeError) as failure:
                raise Denied("invalid_reader_response") from failure
            if metadata.get("error"):
                # Only fixed worker error codes cross this internal protocol.
                code = metadata["error"]
                if not isinstance(code, str) or not code.replace("_", "").isalnum() or len(code) > 64:
                    code = "upstream_unavailable"
                raise Denied(code)
            if status or len(body) > self.max_bytes or metadata.get("size") != len(body):
                raise Denied("invalid_reader_response")
            public_url(metadata["url"])
            return Document(metadata["url"], metadata["content_type"], bytes(body))
        finally:
            if process.poll() is None:
                process.kill()
            process.wait()
            process.stdout.close()
            if not process.stdin.closed:
                try:
                    process.stdin.close()
                except OSError:
                    pass
            if gate_write >= 0:
                os.close(gate_write)
            if unregister is not None:
                unregister()

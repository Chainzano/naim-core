"""Bounded public GET transport. Each redirect resolves and pins a new address."""

from __future__ import annotations

import http.client
import json
import os
from pathlib import Path
import selectors
import subprocess
import sys
import tempfile
import socket
import ssl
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
                 resolver=socket.getaddrinfo, connect=socket.socket, redirects=True):
        self.max_bytes = max_bytes
        self.redirects = redirects
        self.timeout = timeout
        self.resolver = resolver
        self.connect = connect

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
                        raw = ssl.create_default_context().wrap_socket(raw, server_hostname=host)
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
    """

    def __init__(self, *, max_bytes=4 * 1024 * 1024, timeout=20, _worker_command=None):
        self.max_bytes = max_bytes
        self.timeout = timeout
        self._worker_command = _worker_command or [sys.executable, "-I", str(Path(__file__).with_name("transport_worker.py"))]

    def get(self, url: str, control=None, redirects=True) -> Document:
        public_url(url)
        deadline = time.monotonic() + self.timeout
        request = json.dumps({"url": url, "max_bytes": self.max_bytes, "timeout": self.timeout,
                              "redirects": redirects is True}, ensure_ascii=False).encode()
        # stdin is a fixed small request, not a streamed user payload. Children
        # inherit neither ambient credentials/proxy settings nor other FDs.
        gate_read, gate_write = os.pipe()
        try:
            with tempfile.TemporaryFile() as request_file:
                request_file.write(request)
                request_file.seek(0)
                process = subprocess.Popen(self._worker_command, stdin=request_file, stdout=subprocess.PIPE,
                                           stderr=subprocess.DEVNULL, close_fds=True, start_new_session=True,
                                           pass_fds=(gate_read,),
                                           env={"PATH": "/usr/bin:/bin", "PYTHONDONTWRITEBYTECODE": "1",
                                                "NAIM_READER_GATE_FD": str(gate_read)})
        except BaseException:
            os.close(gate_write)
            raise
        finally:
            os.close(gate_read)
        unregister = None
        data = bytearray()
        try:
            # The installed worker cannot start DNS until its process handle
            # has been registered for synchronous cancellation by the broker.
            if control is not None:
                unregister = control(process)
            os.write(gate_write, b"1")
            os.close(gate_write)
            gate_write = -1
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
            if gate_write >= 0:
                os.close(gate_write)
            if unregister is not None:
                unregister()

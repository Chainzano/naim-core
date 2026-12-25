"""Rank-ordered collectives over pinned TLS. Local workers use private Unix sockets."""
import hashlib
import json
from pathlib import Path
import socket
import ssl
import struct
import time
import threading
from concurrent.futures import ThreadPoolExecutor

from lora_channel import Channel, read_exact

FRAME = struct.Struct("!32sQI")  # Digest, sequence, and response size.
LIMIT = 8 * 1024 * 1024
BASE_PORT = 39547


class Link:
    def __init__(self, group, rank, remote, server, profiles, workspace):
        self.server = server
        self.connection = self.listener = None
        self.previous = None
        self.cancelled = threading.Event()
        self.port = BASE_PORT + rank - 1
        self.path = str(workspace / ("rank-" + str(rank) + ".sock"))
        self.tls = None
        self.key = hashlib.sha256(json.dumps(
            [group["id"], group["workers"], rank], sort_keys=True).encode()).digest()
        if remote:
            # Load only the pinned profile selected by Hostd for this node pair.
            pair = dict(id=group["id"], rank=int(not server), world_size=2,
                        primary_node=group["workers"][0]["node_name"], peer_node=remote)
            self.tls = Channel(pair, [], 1, None, profiles / remote)
        if server:
            if remote:
                self.listener = socket.create_server((self.tls.bind, self.port))
            else:
                self.listener = socket.socket(socket.AF_UNIX)
                self.listener.bind(self.path)
                self.listener.listen(1)
            self.listener.settimeout(3)

    def cancel(self):
        self.cancelled.set()
        if self.connection:
            try:
                self.connection.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass

    def close(self):
        self.disconnect()
        if self.listener:
            self.listener.close()
            if not self.tls:
                Path(self.path).unlink(missing_ok=True)

    def disconnect(self):
        if self.connection:
            self.connection.close()
            self.connection = None

    def stream(self):
        if self.connection:
            return self.connection
        if self.server:
            raw = self.listener.accept()[0]
        elif self.tls:
            raw = socket.create_connection((self.tls.host, self.port), timeout=5)
        else:
            raw = socket.socket(socket.AF_UNIX)
            raw.settimeout(5)
            try:
                raw.connect(self.path)
            except Exception:
                raw.close()
                raise
        if self.tls:
            with raw:
                raw.settimeout(8)
                raw = self.tls.context.wrap_socket(
                    raw, server_side=self.server,
                    server_hostname=None if self.server else self.tls.host)
            if raw.getpeercert(binary_form=True) != self.tls.peer:
                raw.close()
                raise ValueError("unexpected training worker certificate")
        raw.settimeout(120)
        self.connection = raw
        return raw

    def retry(self, action):
        end = time.monotonic() + 300
        while True:
            if self.cancelled.is_set():
                raise InterruptedError("training group stopped")
            try:
                stream = self.stream()
                if self.cancelled.is_set():
                    raise InterruptedError("training group stopped")
                return action(stream)
            except (ssl.SSLCertVerificationError, InterruptedError):
                raise
            except OSError:
                self.disconnect()
                if time.monotonic() >= end:
                    raise
                time.sleep(.25)

    def receive(self, header, request_size):
        def read(stream):
            while True:
                message = bytes(read_exact(stream, FRAME.size))
                if message == header:
                    return read_exact(stream, request_size)
                # The sender lost our last response. Replay that result once
                # per request, without adding the sender to a reduction twice.
                if not self.previous or message != self.previous[0]:
                    raise ValueError("worker step, model or settings differ")
                _, result, previous_size = self.previous
                read_exact(stream, previous_size)
                stream.sendall(message)
                if result:
                    stream.sendall(result)
        return self.retry(read)

    def send(self, header, result, request_size):
        self.previous = (header, result, request_size)
        try:
            self.connection.sendall(header)
            # A peer can acknowledge the final header and close immediately.
            # A second, empty write can fail and discard the queued acknowledgment.
            if result:
                self.connection.sendall(result)
        except OSError:
            self.disconnect()

    def submit(self, header, payload):
        def send(stream):
            stream.sendall(header)
            if payload:
                stream.sendall(payload)
            if read_exact(stream, FRAME.size) != header:
                raise ValueError("unexpected group response")
            return read_exact(stream, FRAME.unpack(header)[2])
        return self.retry(send)


class Collective:
    def __init__(self, group, rank, workspace, profiles=Path("/run/naim/group")):
        self.rank, self.sequence = rank, 0
        nodes = [w["node_name"] for w in group["workers"] for _ in w["gpu_ids"]]
        self.world = len(nodes)
        # Keep the primary receive buffers bounded as group size increases.
        self.chunk_bytes = min(LIMIT, 128 * 1024 * 1024 // self.world // 4 * 4)
        self.links = []
        self.pool = ThreadPoolExecutor(max_workers=self.world - 1) if not rank else None
        try:
            for index in ([rank] if rank else range(1, self.world)):
                remote = None if nodes[index] == nodes[0] else nodes[0 if rank else index]
                self.links.append(Link(group, index, remote, not rank, profiles, workspace))
        except Exception:
            self.close()
            raise

    def cancel(self):
        for link in self.links:
            link.cancel()

    def close(self):
        self.cancel()
        if self.pool:
            self.pool.shutdown()
        for link in self.links:
            link.close()

    def reduce(self, label, payload, combine):
        return self._exchange(label, len(payload), payload, combine)

    def broadcast(self, label, source, size, payload):
        """Send a result from one rank to all ranks in a single exchange."""
        if not 0 <= source < self.world:
            raise ValueError("invalid collective source rank")
        if len(payload) != (size if self.rank == source else 0):
            raise ValueError("invalid collective source payload size")
        return self._exchange(f"{label}:{source}", size, payload, lambda values: values[source], source)

    def _exchange(self, label, size, payload, combine, source=None):
        if not 0 <= size <= LIMIT:
            raise ValueError("group frame exceeds chunk size")
        sequence = self.sequence
        self.sequence += 1
        label_bytes = label.encode()

        def header(link):
            digest = hashlib.sha256(link.key + label_bytes).digest()
            return FRAME.pack(digest, sequence, size)

        if self.rank:
            return self.links[0].submit(header(self.links[0]), payload)
        requests = [(link, header(link), size if source is None or rank == source else 0)
                    for rank, link in enumerate(self.links, 1)]
        futures = [self.pool.submit(link.receive, message, request_size)
                   for link, message, request_size in requests]
        value = combine([payload] + [item.result() for item in futures])
        if len(value) != size:
            raise ValueError("invalid collective result size")
        replies = [self.pool.submit(link.send, message, value, request_size)
                   for link, message, request_size in requests]
        for reply in replies:
            reply.result()
        return value

    def finish(self, rounds):
        self.reduce("finish:" + str(rounds), b"", lambda values: b"")
        # A dropped final response must remain replayable until its recipient
        # confirms receipt. An acknowledgment has no further response.
        def acknowledge(link):
            header = FRAME.pack(link.key, self.sequence, 0)
            if self.rank:
                link.retry(lambda stream: stream.sendall(header))
            else:
                link.receive(header, 0)
        if self.rank:
            acknowledge(self.links[0])
        else:
            list(self.pool.map(acknowledge, self.links))

    def mean(self, label, payload):
        import numpy as np

        def average(values):
            array = np.frombuffer(values[0], dtype="<f4").copy()
            for value in values[1:]:
                array += np.frombuffer(value, dtype="<f4")
            array /= len(values)
            if not np.isfinite(array).all():
                raise ValueError("nonfinite model update")
            return memoryview(array).cast("B")

        return self.reduce(label, payload, average)

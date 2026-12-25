"""Two-host LoRA transport. Only the primary owns optimizer state.

A request contains the complete adapter before one optimizer step. Replaying a
request after a lost reply is safe. The secondary never applies a local update.
"""
import hashlib
import ipaddress
import json
import os
import socket
import ssl
import struct
import time
from pathlib import Path


PORT = 39546
HEADER = struct.Struct("!32sq")
MAX_BYTES = 512 * 1024 * 1024


def read_exact(connection, size):
    if not 0 <= size <= MAX_BYTES:
        raise ValueError("invalid LoRA tensor size")
    data = bytearray(size)
    view = memoryview(data)
    while view:
        count = connection.recv_into(view)
        if not count:
            raise ConnectionResetError("LoRA participant disconnected")
        view = view[count:]
    return data


class Channel:
    def __init__(self, group, manifest, size, progress, profile=None):
        profile = profile or Path(os.environ.get("NAIM_LORA_PROFILE", "/run/naim/lora"))
        self.primary = group["rank"] == 0
        if group["world_size"] != 2 or group["rank"] not in (0, 1) or not group["id"]:
            raise ValueError("expected a two-host LoRA assignment")
        if not 0 < size <= MAX_BYTES:
            raise ValueError("LoRA adapter exceeds the exchange limit")
        self.size = size
        self.progress = progress
        identity = [group["id"], group["primary_node"], group["peer_node"], manifest, size]
        self.digest = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).digest()
        endpoint = json.loads((profile / "endpoint.json").read_text())
        self.host = str(ipaddress.IPv4Address(endpoint["host"]))
        self.bind = str(ipaddress.IPv4Address(endpoint.get("bind", "0.0.0.0")))
        self.context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER if self.primary else ssl.PROTOCOL_TLS_CLIENT)
        self.context.minimum_version = ssl.TLSVersion.TLSv1_3
        self.context.verify_mode = ssl.CERT_REQUIRED
        self.context.load_cert_chain(profile / "identity.pem", profile / "key.pem")
        self.context.load_verify_locations(cafile=str(profile / "peer.pem"))
        self.peer = ssl.PEM_cert_to_DER_cert((profile / "peer.pem").read_text())
        self.connection = None
        self.listener = None
        self.retries = 0

    def __enter__(self):
        if self.primary:
            self.listener = socket.create_server((self.bind, PORT), backlog=2)
            self.listener.settimeout(3)
        return self

    def disconnect(self):
        if self.connection:
            self.connection.close()
            self.connection = None

    def __exit__(self, *_):
        self.disconnect()
        if self.listener:
            self.listener.close()

    def connect(self):
        if self.connection is not None:
            return self.connection
        raw = self.listener.accept()[0] if self.primary else socket.create_connection((self.host, PORT), 5)
        with raw:
            raw.settimeout(8)
            stream = self.context.wrap_socket(raw, server_side=self.primary,
                                              server_hostname=None if self.primary else self.host)
        if stream.getpeercert(binary_form=True) != self.peer:
            stream.close()
            raise ValueError("unexpected LoRA peer certificate")
        stream.settimeout(120)
        self.connection = stream
        return stream

    def exchange(self, execute):
        deadline = time.monotonic() + 300
        while True:
            if self.progress.should_stop():
                raise InterruptedError("LoRA exchange stopped")
            try:
                return execute(self.connect())
            except ssl.SSLCertVerificationError:
                raise
            except OSError as error:
                self.disconnect()
                if time.monotonic() >= deadline:
                    raise TimeoutError("LoRA peer unavailable for five minutes") from error
                self.retries += 1
                self.progress.emit("logs", level="warning", message="Reconnecting LoRA peer",
                                   retries=self.retries)
                time.sleep(1)

    def request(self, step, weights):
        header = HEADER.pack(self.digest, step)
        if len(weights) != (0 if step == -1 else self.size):
            raise ValueError("invalid LoRA weight length")

        def send(stream):
            stream.sendall(header)
            stream.sendall(weights)
            if read_exact(stream, HEADER.size) != header:
                raise ValueError("LoRA response does not match the current step")
            if step != -1:
                return read_exact(stream, self.size + 16)

        return self.exchange(send)

    def serve(self, compute):
        last = None

        def respond(stream):
            nonlocal last
            header = read_exact(stream, HEADER.size)
            digest, step = HEADER.unpack(header)
            if digest != self.digest or step < -1:
                raise ValueError("LoRA run, dataset, model or settings differ")
            if step == -1:
                stream.sendall(header)
                return True
            if last is not None and step not in (last, last + 1):
                raise ValueError("LoRA step sequence mismatch")
            last = step
            weights = read_exact(stream, self.size)
            reply = compute(step, weights)
            if len(reply) != self.size + 16:
                raise ValueError("invalid LoRA gradient length")
            stream.sendall(header)
            stream.sendall(reply)
            return False

        while not self.exchange(respond):
            pass

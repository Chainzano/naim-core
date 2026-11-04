"""Private Unix socket service. Images use RAM and never enter a disk queue."""
import argparse
import json
import multiprocessing
import os
from pathlib import Path
import socket
import struct
import threading
import time

from protocol import MAX_BODY, identity, request


def available_memory():
    return next(int(line.split()[1]) * 1024 for line in
                Path("/proc/meminfo").read_text().splitlines() if line.startswith("MemAvailable:"))


def receive(connection):
    def exact(size):
        data = bytearray()
        while len(data) < size:
            part = connection.recv(min(size - len(data), 65536))
            if not part:
                raise ValueError("incomplete_frame")
            data.extend(part)
        return data
    size = struct.unpack("!I", exact(4))[0]
    if not 1 <= size <= MAX_BODY:
        raise ValueError("frame_limit")
    return json.loads(exact(size))


def send(connection, value):
    data = json.dumps(value, separators=(",", ":"), allow_nan=False).encode()
    if len(data) > 128 * 1024:
        raise ValueError("response_limit")
    connection.sendall(struct.pack("!I", len(data)) + data)


def model_worker(channel, model_root):
    # The child is the only process that receives image bytes and loads CUDA.
    # Parent cancellation terminates this child and clears its CPU/GPU buffers.
    from model import VisionModel
    try:
        model = VisionModel(model_root)
        while True:
            metadata, image = channel.recv()
            result = model.predict(metadata, image)
            del image, metadata
            channel.send({"status": "ok", **result})
    except BaseException as error:
        # Never print exception text: provider errors can contain private data.
        try:
            known = {"insufficient_host_memory", "cuda_unavailable", "model_revision_not_qualified", "unexpected_model_code"}
            code = error.args[0] if error.args and isinstance(error.args[0], str) and error.args[0] in known else "vision_worker_failed"
            channel.send({"status": "error", "code": code, "errorType": type(error).__name__})
        except (BrokenPipeError, EOFError, OSError):
            pass
    finally:
        channel.close()


class Coordinator:
    def __init__(self, model_root, *, clock=time.monotonic, memory=available_memory,
                 worker=model_worker, context=None, deadline=60):
        self.root = model_root
        self.clock, self.memory, self.worker = clock, memory, worker
        self.context = context or multiprocessing.get_context("spawn")
        self.deadline = deadline
        self.lock = threading.RLock()
        self.slot = threading.Lock()
        self.leases = {}
        self.closed_epochs = {}
        self.process = self.channel = self.active = None
        self.last_used = self.clock()
        self.last_scope = None

    def valid(self, device, epoch):
        lease = self.leases.get(device)
        now = self.clock()
        return (lease is not None and lease[0] == epoch
                and lease[1] <= now < lease[1] + 5)

    def mark_closed(self, device, epoch):
        if device not in self.closed_epochs and len(self.closed_epochs) >= 128:
            raise ValueError("device_scope_limit")
        epochs = self.closed_epochs.setdefault(device, [])
        if epoch not in epochs:
            epochs.append(epoch)
        del epochs[:-128]

    def expire(self):
        now = self.clock()
        for device, (epoch, touched) in list(self.leases.items()):
            if not touched <= now < touched + 5:
                self.mark_closed(device, epoch)
                del self.leases[device]

    def stop_worker(self):
        if self.process is not None:
            if self.process.is_alive():
                self.process.terminate()
            self.process.join(timeout=2)
            if self.process.is_alive():
                self.process.kill()
                self.process.join(timeout=2)
            self.process.close()
            self.process = None
        if self.channel is not None:
            self.channel.close()
            self.channel = None
        self.last_scope = None

    def control(self, body):
        if not isinstance(body, dict) or set(body) != {"operation", "deviceId", "privacyEpoch"}:
            raise ValueError("invalid_lease_fields")
        device = identity(body["deviceId"])
        epoch = body["privacyEpoch"]
        if type(epoch) is not int or not 0 < epoch < 2**64:
            raise ValueError("invalid_privacy_epoch")
        with self.lock:
            self.expire()
            operation = body["operation"]
            if operation == "lease.close":
                self.mark_closed(device, epoch)
                # A delayed close for an old epoch cannot close a new lease.
                current = self.leases.get(device)
                if current is not None and current[0] == epoch:
                    del self.leases[device]
                    if self.active in [None, (device, epoch)]:
                        self.stop_worker()
                if self.active is None and self.last_scope == (device, epoch):
                    self.stop_worker()
                return {"status": "closed"}
            if operation == "lease.open":
                if epoch in self.closed_epochs.get(device, []):
                    raise ValueError("closed_privacy_epoch")
                if device not in self.closed_epochs and len(self.closed_epochs) >= 128:
                    raise ValueError("device_scope_limit")
                self.closed_epochs.setdefault(device, [])
                if device in self.leases or len(self.leases) >= 128:
                    raise ValueError("lease_already_open_or_limit")
            elif operation == "lease.touch":
                if not self.valid(device, epoch):
                    raise ValueError("privacy_lease_expired")
            else:
                raise ValueError("unsupported_lease_operation")
            self.leases[device] = (epoch, self.clock())
            return {"status": "open", "leaseMs": 5000}

    def perceive(self, body):
        # Do not decode and retain a waiting image when the worker is busy.
        if not self.slot.acquire(blocking=False):
            return {"status": "busy"}
        try:
            if not isinstance(body, dict):
                raise ValueError("invalid_request")
            device = identity(body.get("deviceId"))
            epoch = body.get("privacyEpoch")
            with self.lock:
                if type(epoch) is not int or not self.valid(device, epoch):
                    return {"status": "cancelled", "code": "closed_eyes"}
            metadata, image = request(body)
            device, epoch = metadata["deviceId"], metadata["privacyEpoch"]
            with self.lock:
                if not self.valid(device, epoch):
                    return {"status": "cancelled", "code": "closed_eyes"}
                if self.memory() < 4 * 1024**3:
                    return {"status": "unavailable", "code": "host_memory_reserve"}
                if self.process is None or not self.process.is_alive():
                    self.stop_worker()
                    parent, child = self.context.Pipe()
                    self.process = self.context.Process(target=self.worker, args=(child, self.root), daemon=True)
                    self.process.start()
                    child.close()
                    self.channel = parent
                self.active = (device, epoch)
                self.last_scope = self.active
                # Bound the only write to the private worker pipe. A pipe send
                # can block while a model is loading, so use a small owned thread.
                channel = self.channel
            failure = threading.Event()
            def deliver():
                try:
                    channel.send((metadata, image))
                except (EOFError, OSError, BrokenPipeError):
                    failure.set()
            sender = threading.Thread(target=deliver, daemon=True)
            sender.start()
            began = self.clock()
            try:
                while True:
                    with self.lock:
                        if (not self.valid(device, epoch) or self.memory() < 4 * 1024**3
                                or self.clock() - began >= self.deadline or failure.is_set()):
                            self.stop_worker()
                            return {"status": "cancelled", "code": "privacy_resource_or_deadline"}
                        if self.channel is not None and self.channel.poll():
                            result = self.channel.recv()
                            if not self.valid(device, epoch):
                                return {"status": "cancelled", "code": "closed_eyes"}
                            return {**result, "requestId": metadata["requestId"],
                                    "contextId": metadata["contextId"], "privacyEpoch": epoch}
                        if self.channel is None or self.process is None or not self.process.is_alive():
                            exit_code = self.process.exitcode if self.process is not None else None
                            self.stop_worker()
                            return {"status": "error", "code": "vision_worker_stopped", "workerExitCode": exit_code}
                    time.sleep(0.025)
            finally:
                sender.join(timeout=2)
                if sender.is_alive():
                    with self.lock:
                        self.stop_worker()
                    sender.join(timeout=2)
                with self.lock:
                    self.active = None
                    self.last_used = self.clock()
        except (EOFError, OSError):
            with self.lock:
                self.stop_worker()
            return {"status": "error", "code": "private_vision_channel_closed"}
        finally:
            self.slot.release()

    def collect(self):
        with self.lock:
            now = self.clock()
            self.expire()
            scope_expired = self.last_scope is not None and not self.valid(*self.last_scope)
            if self.process is not None and (not self.leases or
                    (scope_expired and self.active is None) or
                    (self.active is None and now - self.last_used >= 30)):
                self.stop_worker()


def serve(socket_path, model_root, owner_uid):
    path = Path(socket_path)
    directory = path.parent
    info = directory.stat()
    if info.st_uid != os.getuid() or info.st_mode & 0o077 or path.exists() or path.is_symlink():
        raise ValueError("private_socket_directory_required")
    os.umask(0o077)
    coordinator = Coordinator(model_root)
    slots = threading.BoundedSemaphore(4)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as listener:
        listener.bind(str(path))
        listener.listen(4)
        listener.settimeout(0.2)
        def client(connection):
            try:
                with connection:
                    connection.settimeout(65)
                    _, uid, _ = struct.unpack("3i", connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                    if uid != owner_uid:
                        return
                    body = receive(connection)
                    if not isinstance(body, dict) or not isinstance(body.get("operation"), str):
                        raise ValueError("invalid_request")
                    if body["operation"].startswith("lease."):
                        result = coordinator.control(body)
                    else:
                        result = coordinator.perceive(body)
                    send(connection, result)
            except (ValueError, KeyError, TypeError, OSError):
                # No request, response, image, or provider body is logged.
                pass
            finally:
                slots.release()
        try:
            while True:
                coordinator.collect()
                try:
                    connection, _ = listener.accept()
                except socket.timeout:
                    continue
                if not slots.acquire(blocking=False):
                    connection.close()
                    continue
                threading.Thread(target=client, args=(connection,), daemon=True).start()
        finally:
            with coordinator.lock:
                coordinator.stop_worker()
            path.unlink(missing_ok=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", required=True)
    parser.add_argument("--model-root", required=True)
    parser.add_argument("--owner-uid", type=int, required=True)
    options = parser.parse_args()
    serve(options.socket, options.model_root, options.owner_uid)

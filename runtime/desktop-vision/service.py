"""Private Unix socket service. Images use RAM and never enter a disk queue."""
import argparse
from contextlib import contextmanager
import errno
import fcntl
import json
import multiprocessing
import os
from pathlib import Path
import socket
import signal
import stat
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
        self.closed = False
        self.cancelled_contexts = {}
        self.active_context = None
        self.last_context = None

    def close(self):
        with self.lock:
            self.closed = True
            self.leases.clear()
            self.stop_worker()

    def valid(self, device, epoch):
        lease = self.leases.get(device)
        now = self.clock()
        return (not self.closed and lease is not None and lease[0] == epoch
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
        self.cancelled_contexts = {key: at for key, at in self.cancelled_contexts.items() if now-at < 130}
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
        self.last_context = None

    def control(self, body):
        if isinstance(body, dict) and body.get("operation") == "request.cancel":
            if set(body) != {"operation", "deviceId", "privacyEpoch", "contextId"}:
                raise ValueError("invalid_cancel_fields")
            device, context = identity(body["deviceId"]), identity(body["contextId"])
            epoch = body["privacyEpoch"]
            if type(epoch) is not int or not 0 < epoch < 2**64:
                raise ValueError("invalid_privacy_epoch")
            with self.lock:
                self.expire()
                if self.closed or not self.valid(device, epoch):
                    return {"status": "cancelled"}
                key = (device, epoch, context)
                if self.active_context == key or (self.active is None and self.last_context == key):
                    self.stop_worker()
                if len(self.cancelled_contexts) >= 4096 and key not in self.cancelled_contexts:
                    self.mark_closed(device, epoch)
                    del self.leases[device]
                else:
                    self.cancelled_contexts[key] = self.clock()
                return {"status": "cancelled"}
        if not isinstance(body, dict) or set(body) != {"operation", "deviceId", "privacyEpoch"}:
            raise ValueError("invalid_lease_fields")
        device = identity(body["deviceId"])
        epoch = body["privacyEpoch"]
        if type(epoch) is not int or not 0 < epoch < 2**64:
            raise ValueError("invalid_privacy_epoch")
        with self.lock:
            if self.closed:
                raise ValueError("service_stopping")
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
                context = identity(body.get("contextId"))
                if (device, epoch, context) in self.cancelled_contexts:
                    return {"status": "cancelled", "code": "context_cancelled"}
            metadata, image = request(body)
            device, epoch = metadata["deviceId"], metadata["privacyEpoch"]
            with self.lock:
                if not self.valid(device, epoch):
                    return {"status": "cancelled", "code": "closed_eyes"}
                if (device, epoch, metadata["contextId"]) in self.cancelled_contexts:
                    return {"status": "cancelled", "code": "context_cancelled"}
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
                self.active_context = (device, epoch, metadata["contextId"])
                self.last_context = self.active_context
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
                                or (device, epoch, metadata["contextId"]) in self.cancelled_contexts
                                or self.clock() - began >= self.deadline or failure.is_set()):
                            self.stop_worker()
                            return {"status": "cancelled", "code": "privacy_resource_or_deadline"}
                        if self.channel is not None and self.channel.poll():
                            result = self.channel.recv()
                            if not self.valid(device, epoch):
                                return {"status": "cancelled", "code": "closed_eyes"}
                            if (device, epoch, metadata["contextId"]) in self.cancelled_contexts:
                                return {"status": "cancelled", "code": "context_cancelled"}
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
                    self.active_context = None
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


@contextmanager
def private_endpoint(socket_path):
    """Pin a private directory and hold one service lock for the socket lifetime."""
    path = Path(socket_path)
    if not path.is_absolute() or path.parent.resolve() != path.parent:
        raise ValueError("private_socket_directory_required")
    directory = os.open(path.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    lock = None
    listener = None
    bound = None
    try:
        info = os.fstat(directory)
        if info.st_uid != os.getuid() or stat.S_IMODE(info.st_mode) != 0o700:
            raise ValueError("private_socket_directory_required")
        lock = os.open("." + path.name + ".lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW,
                       0o600, dir_fd=directory)
        info = os.fstat(lock)
        if (not stat.S_ISREG(info.st_mode) or info.st_uid != os.getuid()
                or stat.S_IMODE(info.st_mode) != 0o600 or info.st_nlink != 1):
            raise ValueError("private_socket_lock_required")
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        # All path operations use this pinned directory, including bind/probe.
        address = f"/proc/self/fd/{directory}/{path.name}"
        try:
            old = os.stat(path.name, dir_fd=directory, follow_symlinks=False)
        except FileNotFoundError:
            old = None
        if old is not None:
            if (not stat.S_ISSOCK(old.st_mode) or old.st_uid != os.getuid()
                    or stat.S_IMODE(old.st_mode) != 0o600):
                raise ValueError("private_socket_required")
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as probe:
                probe.settimeout(0.2)
                try:
                    probe.connect(address)
                except OSError as error:
                    if error.errno != errno.ECONNREFUSED:
                        raise ValueError("private_socket_active_or_unavailable") from None
                else:
                    raise ValueError("private_socket_active_or_unavailable")
            current = os.stat(path.name, dir_fd=directory, follow_symlinks=False)
            if (current.st_dev, current.st_ino) != (old.st_dev, old.st_ino):
                raise ValueError("private_socket_changed")
            os.unlink(path.name, dir_fd=directory)
        listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        listener.bind(address)
        bound = os.stat(path.name, dir_fd=directory, follow_symlinks=False)
        os.chmod(path.name, 0o600, dir_fd=directory, follow_symlinks=False)
        listener.listen(4)
        listener.settimeout(0.2)
        yield listener
    finally:
        if listener is not None:
            listener.close()
        if bound is not None:
            try:
                current = os.stat(path.name, dir_fd=directory, follow_symlinks=False)
                if (current.st_dev, current.st_ino) == (bound.st_dev, bound.st_ino):
                    os.unlink(path.name, dir_fd=directory)
            except FileNotFoundError:
                pass
        if lock is not None:
            os.close(lock)
        os.close(directory)


def serve(socket_path, model_root, owner_uid):
    os.umask(0o077)
    coordinator = Coordinator(model_root)
    slots = threading.BoundedSemaphore(4)
    stopping = threading.Event()
    connections = set()
    clients_lock = threading.Lock()
    handlers = {}
    if threading.current_thread() is threading.main_thread():
        for number in (signal.SIGTERM, signal.SIGINT):
            handlers[number] = signal.signal(number, lambda *_: stopping.set())
    try:
        with private_endpoint(socket_path) as listener:
            def client(connection):
                try:
                    with connection:
                        connection.settimeout(65)
                        _, uid, _ = struct.unpack("3i", connection.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
                        if uid != owner_uid or stopping.is_set():
                            return
                        body = receive(connection)
                        if stopping.is_set():
                            return
                        if not isinstance(body, dict) or not isinstance(body.get("operation"), str):
                            raise ValueError("invalid_request")
                        if body["operation"].startswith("lease.") or body["operation"] == "request.cancel":
                            result = coordinator.control(body)
                        else:
                            result = coordinator.perceive(body)
                        send(connection, result)
                except (ValueError, KeyError, TypeError, OSError):
                    # No request, response, image, or provider body is logged.
                    pass
                finally:
                    with clients_lock:
                        connections.discard(connection)
                    slots.release()
            try:
                while not stopping.is_set():
                    coordinator.collect()
                    try:
                        connection, _ = listener.accept()
                    except socket.timeout:
                        continue
                    if not slots.acquire(blocking=False):
                        connection.close()
                        continue
                    with clients_lock:
                        connections.add(connection)
                    try:
                        threading.Thread(target=client, args=(connection,), daemon=True).start()
                    except BaseException:
                        with clients_lock:
                            connections.discard(connection)
                        connection.close()
                        slots.release()
                        raise
            finally:
                stopping.set()
                coordinator.close()
                with clients_lock:
                    for connection in connections:
                        try:
                            connection.shutdown(socket.SHUT_RDWR)
                        except OSError:
                            pass
    finally:
        coordinator.close()
        for number, previous in handlers.items():
            signal.signal(number, previous)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--socket", required=True)
    parser.add_argument("--model-root", required=True)
    parser.add_argument("--owner-uid", type=int, required=True)
    options = parser.parse_args()
    serve(options.socket, options.model_root, options.owner_uid)

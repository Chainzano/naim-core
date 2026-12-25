"""One round of synchronous model averaging after each local optimizer step."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import threading
import sys

from group_collective import Collective

_current = None


def current():
    return _current


def rank_seed(seed):
    if not os.environ.get("NAIM_GROUP_DIGEST"):
        return int(seed)
    return (int(seed) + int(os.environ.get("NAIM_GROUP_RANK", "0"))) % (2 ** 32)


def worker_command(command):
    if not os.environ.get("NAIM_GROUP_DIGEST"):
        return command
    if Path(command[0]).name not in {"python", "python3", Path(sys.executable).name}:
        raise ValueError("joint training requires a Python training entrypoint")
    return [command[0], "-m", "group_entry", *command[1:]]


class Updates:
    def __init__(self, channel):
        self.channel = channel
        self.rounds = 0

    def tensors(self, optimizer, args, kwargs):
        import torch
        params = [p for g in optimizer.param_groups for p in g["params"] if p.requires_grad]
        if not params:
            raise ValueError("empty trainable parameter list")
        layout = hashlib.sha256(str([tuple(p.shape) for p in params]).encode()).hexdigest()
        # Fuse small adapter matrices and bound staging memory for large layers.
        capacity = self.channel.chunk_bytes // 4
        pieces = []
        used = 0

        def flush():
            flat = torch.cat(pieces).to(dtype=torch.float32, device="cpu").numpy()
            # Both mean results own a writable buffer for torch.frombuffer.
            result = self.channel.mean(layout, memoryview(flat).cast("B"))
            source = torch.frombuffer(result, dtype=torch.float32).to(pieces[0].device)
            for dst, src in zip(pieces, source.split([x.numel() for x in pieces])):
                dst.copy_(src)

        with torch.no_grad():
            for parameter in params:
                if not parameter.is_floating_point():
                    raise ValueError("expected floating point parameters")
                if not parameter.is_contiguous() and pieces:
                    flush()
                    pieces.clear()
                    used = 0
                view = parameter.reshape(-1)
                original = view
                while view.numel():
                    count = min(capacity - used, view.numel())
                    pieces.append(view[:count])
                    view = view[count:]
                    used += count
                    if used == capacity:
                        flush()
                        pieces.clear()
                        used = 0
                if not parameter.is_contiguous():
                    if pieces:
                        flush()
                        pieces.clear()
                        used = 0
                    parameter.copy_(original.view_as(parameter))
            if pieces:
                flush()
        self.rounds += 1

    def tree(self, model, loss):
        # Each worker proposes one boosting round on a disjoint data shard.
        # Keep the lowest training loss, breaking ties in rank order.
        import math
        if not math.isfinite(loss):
            raise ValueError("invalid candidate loss")
        payload = model.save_raw(raw_format="ubj")
        header = struct.Struct("!dQQ")
        record = header.pack(loss, self.channel.rank, len(payload))
        _, selected, length = header.unpack(self.channel.reduce(
            "boost", record, lambda values: min(values, key=lambda x: header.unpack(x)[:2])))
        if length > 2 ** 31:
            raise ValueError("boosting model exceeds supported package size")
        result = bytearray()
        source = None
        if selected == self.channel.rank:
            # Only the primary retains its last reply. Give it a chunk-sized backing buffer.
            source = payload if self.channel.rank == 0 else memoryview(payload)
        for start in range(0, length, self.channel.chunk_bytes):
            size = min(self.channel.chunk_bytes, length - start)
            data = source[start:start + size] if source is not None else b""
            result.extend(self.channel.broadcast("tree", selected, size, data))
        self.rounds += 1
        return result


@contextmanager
def synchronize():
    global _current
    if not os.environ.get("NAIM_GROUP_DIGEST"):
        yield
        return
    from torch.optim.optimizer import register_optimizer_step_post_hook
    directory = Path(os.environ["NAIM_GROUP_WORK"])
    spec = json.loads(Path(os.environ["NAIM_GROUP_SPEC"]).read_text())
    group = spec["training_group"]
    rank = int(os.environ["NAIM_GROUP_RANK"])
    channel = Collective(group, rank, directory)
    done = threading.Event()

    def watch():
        if not spec.get("output_root"):
            return
        control = Path(spec["output_root"]) / "control.json"
        while not done.wait(.25):
            if control.is_file():
                try:
                    record = json.loads(control.read_text())
                except (OSError, ValueError):
                    continue
                if record.get("action") == "stop" and record.get("assignment_id") == spec.get("assignment_id"):
                    channel.cancel()
                    return

    watcher = threading.Thread(target=watch, daemon=True)
    watcher.start()
    _current = Updates(channel)
    hook = register_optimizer_step_post_hook(_current.tensors)
    try:
        channel.reduce(os.environ["NAIM_GROUP_DIGEST"], b"", lambda values: b"")
        yield
        if _current.rounds < 1:
            raise RuntimeError("no shared optimizer updates")
        channel.finish(_current.rounds)
        (directory / f"{rank}.finished").write_text(str(_current.rounds))
    finally:
        done.set()
        watcher.join()
        hook.remove()
        channel.close()
        _current = None


def entry():
    with synchronize():
        if sys.argv[1] == "-m":
            sys.argv = sys.argv[2:]
            runpy.run_module(sys.argv[0], run_name="__main__", alter_sys=True)
        else:
            sys.argv = sys.argv[1:]
            runpy.run_path(sys.argv[0], run_name="__main__")

"""Use the native PyTorch launcher and one process group per executor."""
from contextlib import contextmanager
from datetime import timedelta
import os
import subprocess
import sys
import time


def launch(module, processes):
    if processes < 2 or int(os.environ.get("WORLD_SIZE", "1")) != 1:
        raise ValueError("launch distributed workers once from the executor supervisor")
    subprocess.run([sys.executable, "-m", "torch.distributed.run", "--standalone", "--local-addr=127.0.0.1",
                    "--nproc-per-node=" + str(processes), "--module", module], check=True)


@contextmanager
def process_group(device, deadline=None):
    import torch.distributed as distributed
    owns_group = int(os.environ.get("WORLD_SIZE", "1")) > 1 and not distributed.is_initialized()
    if owns_group:
        options = {"device_id": device} if device.type == "cuda" else {}
        if deadline is not None:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise InterruptedError("the training window ended before distributed initialization")
            # Vocabulary preparation can keep another rank waiting. Use the
            # existing training window, rather than a shorter collective limit.
            options["timeout"] = timedelta(seconds=remaining)
        distributed.init_process_group("nccl" if device.type == "cuda" else "gloo", **options)
    # A worker error must reach torchrun so it can stop the other workers.
    # Collective shutdown on that path can wait for a peer still in backward.
    yield
    if owns_group:
        distributed.barrier()
        distributed.destroy_process_group()

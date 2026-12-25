"""Run maintained framework entrypoints and forward their scalar progress."""
import os
from pathlib import Path
import subprocess
import time

from executors.framework_support import FrameworkProgress

PROGRESS_FIELDS = {"job_id", "attempt", "ts", "step", "phase", "elapsed_seconds"}

def run(value, command, log_root, *, fp16=False):
    from tensorboard.backend.event_processing.event_accumulator import EventAccumulator
    progress = FrameworkProgress(value)
    readers, seen = {}, {}
    def forward_scalars():
        for path in Path(log_root).rglob("events.out.tfevents.*"):
            if path not in readers:
                readers[path] = EventAccumulator(str(path), size_guidance={"scalars": 1})
            reader = readers[path]
            reader.Reload()
            for tag in reader.Tags().get("scalars", []):
                for scalar in reader.Scalars(tag):
                    if scalar.step <= seen.get((path, tag), -1): continue
                    seen[path, tag] = scalar.step
                    key = "framework_" + tag if tag in PROGRESS_FIELDS else tag
                    progress.emit("metrics", phase="framework-training", step=scalar.step, **{key: scalar.value})
    from group_optimizer import worker_command
    environment = {**os.environ, "HF_HUB_OFFLINE": "1", "TRANSFORMERS_OFFLINE": "1"}
    if fp16 and os.environ.get("NAIM_GROUP_DIGEST"):
        environment["NAIM_GROUP_ACCELERATE_FP16"] = "1"
    process = subprocess.Popen(worker_command(command), env=environment)
    try:
        while process.poll() is None:
            # The pinned entrypoints read the assignment control file. A second
            # stop signal can interrupt their native save or final export.
            # The outer lease watchdog still enforces the original deadline.
            forward_scalars()
            time.sleep(.5)
        if process.returncode:
            raise RuntimeError("framework training exited with code " + str(process.returncode))
    finally:
        if process.poll() is None:
            process.terminate()
            try: process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill(); process.wait()
        forward_scalars()

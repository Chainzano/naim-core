"""Run maintained framework entrypoints and forward their scalar progress."""
import os
from pathlib import Path
import signal
import subprocess
import time

from executor_sdk import stopped
from executors.framework_support import FrameworkProgress


def run(value, command, log_root):
    from tensorboard.backend.event_processing.event_accumulator import EventAccumulator
    progress = FrameworkProgress(value)
    readers, seen = {}, {}
    process = subprocess.Popen(command, env={**os.environ, "HF_HUB_OFFLINE": "1", "TRANSFORMERS_OFFLINE": "1"})
    try:
        while process.poll() is None:
            if stopped():
                process.send_signal(signal.SIGINT)
                try: process.wait(timeout=3)
                except subprocess.TimeoutExpired: process.terminate()
                raise InterruptedError("framework training stopped; periodic checkpoints are retained")
            for path in Path(log_root).rglob("events.out.tfevents.*"):
                reader = readers.setdefault(path, EventAccumulator(str(path), size_guidance={"scalars": 1}))
                reader.Reload()
                for tag in reader.Tags().get("scalars", []):
                    for scalar in reader.Scalars(tag):
                        if scalar.step <= seen.get((path, tag), -1): continue
                        seen[path, tag] = scalar.step
                        progress.emit("metrics", phase="framework-training", step=scalar.step, **{tag: scalar.value})
            time.sleep(.5)
        if process.returncode:
            raise RuntimeError("framework training exited with code " + str(process.returncode))
    finally:
        if process.poll() is None:
            process.terminate()
            try: process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill(); process.wait()

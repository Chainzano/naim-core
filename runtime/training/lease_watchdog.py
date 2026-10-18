"""Enforce a controller GPU lease before importing any training framework."""

import argparse
import json
import math
import os
import signal
import subprocess
import sys
import time
from pathlib import Path


def deadline(job):
    value = job.get("gpu_lease_deadline_monotonic_ms")
    if isinstance(value, bool) or not isinstance(value, int) or value <= 0:
        raise ValueError("The GPU lease has no valid local deadline.")
    boot = job.get("gpu_lease_boot_id")
    if not boot or Path("/proc/sys/kernel/random/boot_id").read_text().strip() != boot:
        raise ValueError("The GPU lease belongs to another host boot.")
    return value / 1000


def request_stop(job, reason):
    root = Path(job["output_root"])
    if reason == "gpu_lease_deadline":
        limit = job.get("training_config", {}).get("workflow_limit_reason")
        if limit in {"time_limit", "gpu_budget"}:
            reason = limit
    temporary = root / f".lease-control-{os.getpid()}.tmp"
    try:
        temporary.write_text(json.dumps({"action": "stop", "assignment_id": job["assignment_id"], "reason": reason}))
        temporary.replace(root / "control.json")
    finally:
        temporary.unlink(missing_ok=True)


def supervise(command, end, *, grace=30.0, margin=2.0, on_stop=None):
    """Keep the original deadline across worker restarts and delayed starts."""
    if not command or not math.isfinite(end) or not all(math.isfinite(v) and v >= 0 for v in (grace, margin)):
        raise ValueError("Use a command and finite lease times.")
    kill_at = end - margin
    if kill_at <= time.monotonic():
        return 124
    grace = min(grace, max(0.1, (kill_at - time.monotonic()) * 0.25))
    process = subprocess.Popen(command, start_new_session=True)
    stopping = False
    requested = False

    def stop_requested(_signum, _frame):
        nonlocal requested
        requested = True

    previous = {sig: signal.signal(sig, stop_requested) for sig in (signal.SIGTERM, signal.SIGINT)}

    def send(sig):
        try:
            os.killpg(process.pid, sig)
        except ProcessLookupError:
            pass

    try:
        while process.poll() is None:
            now = time.monotonic()
            if now >= kill_at:
                send(signal.SIGKILL)
                process.wait()
                return 124
            if (requested or now >= kill_at - grace) and not stopping:
                stopping = True
                if on_stop:
                    on_stop("operator_stop" if requested else "gpu_lease_deadline")
                else:
                    send(signal.SIGTERM)
            time.sleep(min(0.1, max(0.001, kill_at - now)))
        return process.returncode
    finally:
        # A framework launcher must not leave GPU children after it exits.
        send(signal.SIGKILL)
        process.wait()
        for sig, handler in previous.items():
            signal.signal(sig, handler)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--job-file", type=Path, required=True)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    try:
        job = json.loads(args.job_file.read_text())
        end = deadline(job)
        return supervise(command, end, on_stop=lambda reason: request_stop(job, reason))
    except (ValueError, OSError, KeyError) as error:
        print(f"GPU lease rejected: {error}", file=sys.stderr, flush=True)
        return 125


if __name__ == "__main__":
    raise SystemExit(main())

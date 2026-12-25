"""Rank-zero progress, bounded execution, and cooperative checkpoint control."""
import json
import hashlib
import os
import time
from pathlib import Path


def atomic_json(path, value):
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    temporary = path.with_suffix(path.suffix + ".tmp")
    temporary.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


class ValidationStopped(InterruptedError):
    """A requested stop interrupted a validation batch."""


def worker_report_path(root, assignment):
    return Path(root) / "reports" / f"worker-{assignment}.json"


class Progress:
    def __init__(self, job, *, group_worker=False):
        self.job = job
        self.group_worker = group_worker
        self.root = Path(job["output_root"])
        self.root.mkdir(parents=True, exist_ok=True)
        self.config = job.get("training_config", {})
        if self.config.get("gpu_budget_hours") and not self.config.get("gpu_budget_path"):
            self.config["gpu_budget_path"] = str(self.root / "gpu-budget.jsonl")
        self.started = time.monotonic()
        self.rank = int(os.environ.get("RANK", "0"))
        self.attempt = job.get("assignment_id", 0)
        self.stop_reason = ""
        self._last_verification = float("-inf")

    def emit(self, kind, **values):
        if self.rank != 0:
            return
        if kind == "metrics" and self.config.get("gpu_budget_path"):
            import fcntl
            path = Path(self.config["gpu_budget_path"])
            if path.exists():
                with path.open(encoding="utf-8") as ledger:
                    fcntl.flock(ledger, fcntl.LOCK_SH)
                    spent = sum(json.loads(line)["gpu_seconds"] for line in ledger if line.strip())
                values["gpu_budget_used_hours"] = (spent + (time.monotonic() - self.started) * len(self.config.get("gpu_ids", []))) / 3600
        event = {"job_id": self.job["job_id"], "attempt": self.attempt,
                 "ts": int(time.time()), "elapsed_seconds": round(time.monotonic() - self.started, 3), **values}
        with (self.root / (kind + ".jsonl")).open("a", encoding="utf-8") as handle:
            handle.write(json.dumps(event, ensure_ascii=False, allow_nan=False) + "\n")

    def verification_progress(self, path, done, total):
        now = time.monotonic()
        if now - self._last_verification < 2:
            return
        self._last_verification = now
        if self.should_stop():
            raise InterruptedError("input verification stopped: " + self.stop_reason)
        self.emit("metrics", phase="verifying-inputs", verification_file=Path(path).name,
                  verification_file_bytes=done, verification_file_total_bytes=total)

    def download_progress(self, **context):
        """Use the Hub's progress hook without terminal-only progress output."""
        from tqdm.auto import tqdm
        progress = self

        class DownloadProgress(tqdm):
            def __init__(self, *args, **kwargs):
                kwargs["disable"] = False
                super().__init__(*args, **kwargs)
                self._last_progress = 0
                self._reported_bytes = None
                self._report()

            def display(self, *args, **kwargs):
                pass

            def _report(self):
                now = time.monotonic()
                previous = self._reported_bytes
                elapsed = now - self._last_progress
                if previous is not None and self.n == previous:
                    return
                self._last_progress = now
                self._reported_bytes = self.n
                progress.emit("metrics", **context, download_bytes=int(self.n),
                              download_total_bytes=int(self.total) if self.total is not None else None,
                              download_bytes_per_second=max(0, self.n - previous) / elapsed
                              if previous is not None and elapsed > 0 else None)

            def update(self, n=1):
                result = super().update(n)
                if time.monotonic() - self._last_progress >= 2:
                    self._report()
                return result

            def close(self):
                if hasattr(self, "_reported_bytes") and self._reported_bytes != self.n:
                    self._report()
                super().close()

        return DownloadProgress

    def should_stop(self):
        # All ranks check the same control file at a training step boundary.
        limit = float(self.config.get("max_runtime_seconds", 0))
        if limit > 0 and time.monotonic() - self.started >= limit:
            self.stop_reason = self.config.get("workflow_limit_reason", "time_limit")
        budget_path = self.config.get("gpu_budget_path")
        if budget_path and self.config.get("gpu_budget_hours"):
            import fcntl
            path = Path(budget_path)
            path.parent.mkdir(parents=True, exist_ok=True)
            with path.open("a+", encoding="utf-8") as ledger:
                fcntl.flock(ledger, fcntl.LOCK_SH)
                ledger.seek(0)
                spent = sum(json.loads(line)["gpu_seconds"] for line in ledger if line.strip())
            current = (time.monotonic() - self.started) * len(self.config.get("gpu_ids", []))
            shutdown_margin = float(self.config.get("gpu_budget_shutdown_seconds", 0))
            if spent + current >= float(self.config["gpu_budget_hours"]) * 3600 - shutdown_margin:
                self.stop_reason = "gpu_budget"
        control_path = self.root / "control.json"
        if control_path.exists():
            control = json.loads(control_path.read_text(encoding="utf-8"))
            if control.get("action") == "stop" and control.get("assignment_id") == self.attempt:
                reason = control.get("reason")
                self.stop_reason = reason if reason in {"time_limit", "gpu_budget", "operator_stop"} else (
                    "gpu_budget" if reason == "gpu_lease_deadline" else "operator_stop")
        return bool(self.stop_reason)

    def report(self, status, **values):
        if self.rank == 0:
            report = {
                "job_id": self.job["job_id"], "assignment_id": self.attempt,
                "status": status, "dry_run": bool(self.config.get("dry_run", False)),
                "elapsed_seconds": round(time.monotonic() - self.started, 3),
                "world_size": int(os.environ.get("WORLD_SIZE", "1")),
                "stop_reason": self.stop_reason,
                "gpu_count": 0 if self.config.get("dry_run") else len(self.config.get("gpu_ids", [])),
                "checkpoints": [
                    {"path": str(path), "resumable": (path / "trainer_state.json").exists() and (
                        (path / "optimizer.pt").exists() or (
                            (path / "optimizer.safetensors").exists() and (path / "lora-state.json").exists()
                        )
                    )}
                    for path in sorted(self.root.glob("checkpoint-*")) if path.is_dir()
                ], **values}
            budget_path = self.config.get("gpu_budget_path")
            if budget_path and status in {"completed", "stopped", "failed"}:
                import fcntl
                Path(budget_path).parent.mkdir(parents=True, exist_ok=True)
                with Path(budget_path).open("a+", encoding="utf-8") as ledger:
                    fcntl.flock(ledger, fcntl.LOCK_EX)
                    ledger.seek(0)
                    rows = [json.loads(line) for line in ledger if line.strip()]
                    if not any(row["job_id"] == self.job["job_id"] and row["assignment_id"] == self.attempt for row in rows):
                        ledger.seek(0, 2)
                        entry = {"job_id": self.job["job_id"], "assignment_id": self.attempt,
                                 "gpu_seconds": report["elapsed_seconds"] * report["gpu_count"]}
                        ledger.write(json.dumps(entry) + "\n")
                        rows.append(entry)
                    report["gpu_budget_used_hours"] = sum(row["gpu_seconds"] for row in rows) / 3600
            if self.group_worker:
                atomic_json(worker_report_path(self.root, self.attempt), report)
                return
            atomic_json(self.root / "training-report.json", report)
            atomic_json(self.root / "reports" / f"assignment-{self.attempt}.json", report)


class FinalizationProgress(Progress):
    def __init__(self, job, *, completed_stop_reason=None):
        super().__init__(job)
        self.completed_stop = None
        path = self.root / "control.json"
        if completed_stop_reason and path.is_file():
            revision = self._control_revision(path)
            control = json.loads(path.read_text())
            if (revision == self._control_revision(path)
                    and control.get("assignment_id") == self.attempt and control.get("action") == "stop"
                    and control.get("reason", "operator_stop") == completed_stop_reason):
                self.completed_stop = revision

    @staticmethod
    def _control_revision(path):
        state = path.stat()
        return state.st_dev, state.st_ino, state.st_size, state.st_mtime_ns, state.st_ctime_ns

    def should_stop(self):
        # The compute deadline is finished. A new operator stop still applies.
        path = self.root / "control.json"
        if not path.exists(): return False
        if self.completed_stop is not None and self._control_revision(path) == self.completed_stop:
            return False
        control = json.loads(path.read_text())
        return (control.get("assignment_id") == self.attempt and control.get("action") == "stop"
                and control.get("reason", "operator_stop") == "operator_stop")


def frozen_parameter_hash(module):
    import torch
    digest = hashlib.sha256()
    for name, parameter in module.named_parameters():
        if not parameter.requires_grad:
            digest.update(name.encode("utf-8"))
            digest.update(parameter.detach().cpu().contiguous().view(torch.uint8).numpy().tobytes())
    return digest.hexdigest()


def trainer_callback(progress):
    from transformers import TrainerCallback
    import torch

    class Callback(TrainerCallback):
        last_progress = 0
        validation_batches = 0

        def stop_requested(self, args):
            stop = progress.should_stop()
            if torch.distributed.is_initialized():
                reasons = {"": 0, "time_limit": 1, "operator_stop": 2, "gpu_budget": 3}
                flag = torch.tensor(reasons[progress.stop_reason], device=args.device)
                torch.distributed.all_reduce(flag, op=torch.distributed.ReduceOp.MAX)
                progress.stop_reason = {code: reason for reason, code in reasons.items()}[int(flag.item())]
                stop = bool(flag.item())
            return stop

        def on_train_begin(self, args, state, control, **kwargs):
            if self.stop_requested(args):
                raise InterruptedError("Training stopped before its first optimizer step: " + progress.stop_reason)

        def on_prediction_step(self, args, state, control, **kwargs):
            self.validation_batches += 1
            if progress.rank == 0 and time.monotonic() - self.last_progress >= 2:
                progress.emit("metrics", phase="validating", step=state.global_step,
                              validation_batches=self.validation_batches)
                self.last_progress = time.monotonic()
            if self.stop_requested(args):
                # Trainer does not break its evaluation loop on should_training_stop.
                raise ValidationStopped("Validation stopped at optimizer step " + str(state.global_step)
                                        + ": " + progress.stop_reason)
            return control

        def on_evaluate(self, args, state, control, **kwargs):
            self.validation_batches = 0
            return control

        def on_log(self, args, state, control, logs=None, **kwargs):
            progress.emit("metrics", step=state.global_step, max_steps=state.max_steps,
                          progress_percent=100 * state.global_step / max(1, state.max_steps), **(logs or {}))

        def on_step_end(self, args, state, control, **kwargs):
            if progress.rank == 0 and time.monotonic() - self.last_progress >= 2:
                progress.emit("metrics", step=state.global_step, max_steps=state.max_steps,
                              progress_percent=100 * state.global_step / max(1, state.max_steps))
                self.last_progress = time.monotonic()
            if self.stop_requested(args):
                control.should_training_stop = True
                control.should_save = True
                control.should_evaluate = False
            return control

    return Callback()

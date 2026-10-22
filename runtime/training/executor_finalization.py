"""Check exported executor results on CPU after the GPU process has exited."""
import argparse
import json
import os
import time
from pathlib import Path

from executor_runtime import checked_request, validate_result
from progress import Progress, atomic_json


class FinalizationProgress(Progress):
    def should_stop(self):
        # The compute deadline is finished. A new operator stop still applies.
        path = self.root / "control.json"
        if not path.exists(): return False
        control = json.loads(path.read_text())
        return (control.get("assignment_id") == self.attempt and control.get("action") == "stop"
                and control.get("reason", "operator_stop") == "operator_stop")


def finalize(job):
    started = time.monotonic()
    root = Path(job["output_root"])
    request, manifest, operation = checked_request(job)
    receipt_path = root / "reports" / f'assignment-{job["assignment_id"]}.json'
    receipt = json.loads(receipt_path.read_text())
    if receipt.get("assignment_id") != job["assignment_id"] or receipt.get("job_id") != job["job_id"]:
        raise ValueError("the compute receipt belongs to different work")
    reason = receipt.get("stop_reason", "")
    recovering = job.get("recover_exported_result", False)
    checked_retry = (receipt.get("status") in {"completed", "stopped"}
                     and receipt.get("result_finalization", {}).get("status") == "verified"
                     and receipt.get("executor_image") == manifest["image"])
    if receipt.get("status") != "finalizing" and not checked_retry:
        if not recovering or receipt.get("status") != "failed":
            raise ValueError("only exported or failed timed-out work can be finalized")
        control = json.loads((root / "control.json").read_text())
        if control.get("assignment_id") != job["assignment_id"] or control.get("action") != "stop":
            raise ValueError("the saved stop request belongs to different work")
        reason = control.get("reason")
        if reason not in {"time_limit", "gpu_budget"}:
            raise ValueError("a failed computation cannot be accepted as a timed export")
    elif not checked_retry and receipt.get("executor_exit_code") and not reason:
        raise ValueError("the executor did not finish its computation")
    progress = FinalizationProgress({**job, "training_config": {}})
    progress.emit("events", phase="finalizing", operation=operation["id"], gpu_count=0)
    value = validate_result(json.loads((root / "executor-result.json").read_text()),
                            operation, root, request["inputs"], progress=progress)
    # Keep the original GPU duration. CPU verification must never charge a
    # second GPU interval or change the identity of the computing executor.
    report = {"job_id": job["job_id"], "assignment_id": job["assignment_id"],
              "elapsed_seconds": receipt["elapsed_seconds"],
              "gpu_count": receipt["gpu_count"], "stop_reason": reason,
              "executor_id": manifest["id"], "executor_version": manifest["version"],
              "executor_image": manifest["image"]}
    protected = set(report) | {"status", "compute_status", "storage_publication", "error_message",
                               "gpu_budget_used_hours", "result_finalization"}
    report.update({key: item for key, item in value.items() if key not in protected})
    report["status"] = "stopped" if reason else "completed"
    report["result_finalization"] = {"status": "verified", "recovered_export": recovering,
        "image": os.environ.get("NAIM_TRAINING_RUNTIME_IMAGE", manifest["image"]),
        "elapsed_seconds": round(time.monotonic() - started, 3)}
    # Retain the original failure as evidence. A retry cannot erase its receipt.
    if recovering and receipt.get("status") == "failed":
        original = receipt_path.with_suffix(".before-finalization.json")
        if not original.exists(): atomic_json(original, receipt)
    atomic_json(receipt_path, report)
    atomic_json(root / "training-report.json", report)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--job-file", required=True)
    args = parser.parse_args()
    finalize(json.loads(Path(args.job_file).read_text()))


if __name__ == "__main__":
    main()

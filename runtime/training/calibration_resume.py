"""Reuse only complete candidate checks with the same inputs and runtime."""
import hashlib
import json
from pathlib import Path

from executor_sdk import artifact, checksum
from input_verification import verify_files
from progress import atomic_json


def identity(job):
    config = dict(job["training_config"])
    for key in ["calibration_resume_root", "gpu_budget_path", "gpu_budget_hours", "max_runtime_seconds",
                "workflow_deadline_seconds", "workflow_reserved_hours", "gpu_budget_shutdown_seconds",
                "gpu_lease_id", "storage_publication", "validation_source", "dataset_root",
                "initial_reader_path", "vocabulary_root", "word_vocabulary_source"]:
        config.pop(key, None)
    config["dataset_sources"] = [{key: value for key, value in source.items() if key != "dataset_root"}
                                 for source in config.get("dataset_sources", [])]
    model = artifact("model", job["base_model_path"])
    candidates = [{"label": item["label"], "step": item.get("step"), "measured_sha256": checksum(item["path"])}
                  for item in config.pop("calibration_checkpoints", [])]
    source = Path(job.get("dataset_source", ""))
    value = {"schema_version": 1, "runtime": config.get("training_image"), "config": config,
             "model_sha256": model["sha256"], "candidates": candidates,
             "validation_sha256": checksum(source) if source.is_file() else None}
    return hashlib.sha256(json.dumps(value, sort_keys=True, allow_nan=False).encode()).hexdigest()


def load(root, expected, progress):
    path = Path(root) / "calibration-resume.json"
    if not path.is_file():
        return []
    value = json.loads(path.read_text())
    if value.get("identity") != expected:
        progress.emit("events", phase="candidate-resume-rejected", message="Saved candidate checks have different inputs or runtime.")
        return []
    rows = value["candidates"]
    for row in rows:
        report = row["report"]
        if report.get("status") != "completed" or not report.get("complete"):
            raise ValueError("saved candidate check is incomplete")
        relative = Path(row["artifact_relative_path"])
        if relative.is_absolute() or ".." in relative.parts:
            raise ValueError("saved candidate artifact must stay inside its attempt")
        artifact_root = Path(root) / relative
        if not artifact_root.resolve().is_relative_to(Path(root).resolve()):
            raise ValueError("saved candidate artifact leaves its attempt")
        actual = {path.relative_to(artifact_root).as_posix() for path in artifact_root.rglob("*") if path.is_file()}
        if actual != {entry["path"] for entry in row["files"]} or any(path.is_symlink() for path in artifact_root.rglob("*")):
            raise ValueError("saved candidate file set changed")
        verify_files(artifact_root, row["files"], expected, progress)
        if checksum(artifact_root / "reader.safetensors") != row["source_sha256"]:
            raise ValueError("saved calibrated reader changed")
        row["artifact_path"] = str(artifact_root)
        report["artifact_path"] = str(artifact_root)
    return rows


def save(root, key, rows):
    checked = []
    for row in rows:
        measured = artifact("model", row["artifact_path"])
        checked.append({**row, "artifact_relative_path": Path(row["artifact_path"]).relative_to(root).as_posix(),
                        "files": measured["files"]})
    atomic_json(Path(root) / "calibration-resume.json", {"schema_version": 1, "identity": key, "candidates": checked})

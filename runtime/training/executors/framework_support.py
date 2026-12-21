"""File, CUDA and progress support shared by framework executors."""
import json
import os
from pathlib import Path
import time

from artifact_transfer import safe_relative, verify, verify_selected
from executor_sdk import artifact, emit, stopped
from progress import Progress


def cuda(value):
    import torch
    if not value.get("resources", {}).get("gpu_ids") or not torch.cuda.is_available():
        raise ValueError("model computation requires explicitly allocated CUDA devices")
    device = torch.device("cuda", int(os.environ.get("LOCAL_RANK", "0")))
    torch.cuda.set_device(device)
    torch.cuda.reset_peak_memory_stats()
    return device


def checked_input(value, key, *, files=None):
    item = value["inputs"][key]
    for selected in item if isinstance(item, list) else [item]:
        if files is None:
            verify(selected, FrameworkProgress(value))
        else:
            verify_selected(selected, files, FrameworkProgress(value))
    return item


def records(dataset, split):
    path = Path(dataset["path"]) / safe_relative(split + ".jsonl")
    with path.open(encoding="utf-8") as stream:
        for line in stream:
            if stopped():
                raise InterruptedError("dataset read stopped")
            if line.strip():
                yield json.loads(line)


def model_output(value, path, family, model_format, **metadata):
    import torch
    from model_provenance import save_model_origin
    save_model_origin(value, path, family, model_format)
    profiled = value["parameters"].get("profile_only", False)
    if value["operation"] != "train":
        profiled = profiled or value.get("inputs", {}).get("model", {}).get("profile_only", False)
    observations = {"torch_peak_allocated_bytes": torch.cuda.max_memory_allocated(),
                    "memory_measurement": "torch_allocator_only"}
    total = metadata.pop("device_memory_bytes", None)
    if total:
        observations.update(gpu_total_memory_bytes=total,
                            peak_allocated_fraction=observations["torch_peak_allocated_bytes"] / total)
    if "training_process_memory_measured" in metadata:
        observations["training_process_memory_measured"] = metadata.pop("training_process_memory_measured")
    dataset = value.get("inputs", {}).get("dataset", {})
    if dataset.get("sha256") and dataset.get("format") == "naim-records-v1":
        metadata["quality_dataset_id"] = dataset["sha256"]
    return artifact("model", path, format=model_format, family=family,
                    runtime_image=value["resources"]["image"],
                    profile_only=profiled,
                    observations=observations, **metadata)


def evaluation(value, model, dataset, split, metrics, **metadata):
    from executors.quality_evidence import coverage
    return {"kind": "report", "complete": True, "candidate_id": model["sha256"],
            "evidence_version": 2, "coverage": coverage(dataset, split, metrics),
            "node_name": os.environ.get("NAIM_EXECUTOR_NODE", ""),
            "gpu_ids": value.get("resources", {}).get("gpu_ids", []),
            "model_source": {"source_stage_id": model.get("workflow_stage_id"),
                             "source_result_id": model.get("workflow_result_id"),
                             "source_handle": model.get("workflow_output_key", "output")},
            "acceptance_eligible": not model.get("profile_only", False),
            "dataset_manifest_sha256": dataset.get("sha256"), "split": split,
            "evaluation": metrics, **metadata}


class FrameworkProgress(Progress):
    """Keep library callbacks; the outer executor owns cost accounting."""
    def __init__(self, value):
        super().__init__({"job_id": value["job_id"], "assignment_id": value["assignment_id"],
                          "output_root": value["output_root"], "training_config": {}})
        self.reported = None
        self.started = value.get("started_monotonic", self.started)

    def should_stop(self):
        if super().should_stop(): return True
        if stopped():
            self.stop_reason = "operator_stop"
        return bool(self.stop_reason)

    def emit(self, kind, **values):
        if self.rank == 0:
            emit(kind, **{"elapsed_seconds": round(time.monotonic() - self.started, 3), **values})

    def report(self, status, **values):
        self.reported = {"status": status, **values}

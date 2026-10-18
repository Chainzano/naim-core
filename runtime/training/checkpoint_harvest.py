"""Verify a completed native save after model computation has ended."""
import argparse
import json
from pathlib import Path

from checkpoint_catalog import checked_catalog
from executor_runtime import operation_for, validate_manifest, validate_result
from progress import atomic_json
from training_checkpoint import MARKER, capture_checkpoint


def harvest(job):
    root = Path(job["output_root"]).resolve(strict=True)
    config = job["training_config"]
    manifest = validate_manifest(config["executor_manifest"])
    operation = operation_for(manifest, config["executor_operation"])
    request = json.loads((root / "executor-request.json").read_text())
    expected = {"schema_version": 1, "job_id": job["job_id"],
                "assignment_id": job["assignment_id"], "output_root": job["output_root"],
                "operation": operation["id"], "parameters": config["executor_parameters"],
                "inputs": config.get("executor_inputs", {}),
                "resources": {"image": manifest["image"], "gpu_ids": config.get("gpu_ids", [])}}
    if any(request.get(key) != item for key, item in expected.items()):
        raise ValueError("checkpoint recovery request differs from its assigned work")
    record = checked_catalog(request)
    if record is None:
        return None
    ports = [port for port in operation["outputs"] if port["type"] == "checkpoint" and
             record["format"] in port.get("formats", [])]
    if len(ports) != 1:
        raise ValueError("the native checkpoint format has no declared output port")
    marker = json.loads((Path(record["path"]) / MARKER).read_text())
    restores = marker.get("restores")
    if not isinstance(restores, list) or not restores or not all(isinstance(key, str) and key for key in restores):
        raise ValueError("the native checkpoint has no complete recovery declaration")
    state = {key: item for key, item in marker.items() if key not in {"context", "step", "mode", "restores"}}
    checkpoint = capture_checkpoint(request, record["path"], record["framework"],
                                    record["format"], record["step"], restores, **state)
    value = validate_result({"schema_version": 1, "outputs": {ports[0]["key"]: checkpoint}},
                            operation, root, request["inputs"], checkpoint_only=True)
    value.update(job_id=job["job_id"], assignment_id=job["assignment_id"],
                 executor_image=manifest["image"], checkpoint_recovery={"status": "verified",
                 "mode": "full_state", "step": record["step"]})
    atomic_json(root / "checkpoint-recovery.json", value)
    return value


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--job-file", required=True)
    args = parser.parse_args()
    harvest(json.loads(Path(args.job_file).read_text()))


if __name__ == "__main__":
    main()

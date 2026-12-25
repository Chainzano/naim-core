"""Start exactly one isolated process per local GPU in a controller assignment."""
import copy
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from progress import atomic_json, worker_report_path


def validate(job):
    group = job["training_group"]
    config = job["training_config"]
    if (group["mode"] not in ("joint", "independent") or not group["id"]
            or "lora_group" in job or config.get("dry_run") or config.get("trust_remote_code")):
        raise ValueError("invalid training group")
    if config.get("executor_manifest"):
        operations = config["executor_manifest"]["operations"]
        active = next(item for item in operations if item["id"] == config["executor_operation"])
        if active.get("category") != "train" or not active["resources"].get("training_group"):
            raise ValueError("the installed executor does not support training groups")
    nodes = set()
    offset = 0
    local = False
    for index, worker in enumerate(group["workers"]):
        node = worker["node_name"]
        devices = worker["gpu_ids"]
        if (not node or node in nodes or not isinstance(devices, list)
                or not devices or any(not isinstance(d, str) or not d for d in devices)
                or len(set(devices)) != len(devices)):
            raise ValueError("select distinct workers and local devices")
        nodes.add(node)
        if index == group["node_index"]:
            local = (node == job["node_name"] and len(config["gpu_ids"]) == len(devices)
                     and len(set(config["gpu_ids"])) == len(devices)
                     and offset == group["rank_offset"])
        offset += len(devices)
    if not local or offset != group["world_size"] or offset < 2:
        raise ValueError("training group differs from local assignment")


def describe(job, local):
    group = job["training_group"]
    rank = group["rank_offset"] + local
    item = copy.deepcopy(job)
    config = item["training_config"]
    config["gpu_ids"] = [config["gpu_ids"][local]]
    if local:
        root = Path(job["output_root"]) / "workers" / str(rank)
        same_attempt = bool(config.get("resume_from_checkpoint")) and not config.get("previous_output_root")
        if root.parent.is_symlink() or root.is_symlink():
            raise ValueError("invalid rank workspace")
        root.mkdir(parents=True, exist_ok=same_attempt)
        item["output_root"] = str(root)
        item["adapter_artifact_path"] = str(root / "adapter")
        if config.get("previous_output_root"):
            config["previous_output_root"] = str(Path(config["previous_output_root"]) / "workers" / str(rank))
        config.pop("storage_publication", None)
        config.pop("gpu_budget_path", None)
        config.pop("gpu_budget_hours", None)
    if config.get("resume_from_checkpoint") is True:
        from transformers.trainer_utils import get_last_checkpoint
        previous = Path(config.get("previous_output_root") or item["output_root"])
        step = config.get("training_resume_step")
        if step is not None:
            if type(step) is not int or step <= 0 or group["mode"] != "joint":
                raise ValueError("invalid common checkpoint selection")
            checkpoint = previous / f"checkpoint-{step}"
        else:
            latest = get_last_checkpoint(str(previous))
            checkpoint = Path(latest) if latest else None
        if not checkpoint or checkpoint.is_symlink() or not (checkpoint / "trainer_state.json").is_file():
            raise ValueError("no local checkpoint for this worker")
        if step and json.loads((checkpoint / "trainer_state.json").read_text())["global_step"] != step:
            raise ValueError("unexpected checkpoint step")
        config["resume_from_checkpoint"] = str(checkpoint)
    if config.get("lora_peer_node"):
        raise ValueError("select either a group or the two-host LoRA profile")
    if group["mode"] == "independent":
        config["seed"] = (config.get("seed", 42) + rank) % (2 ** 32)
    return item


def identity(job):
    config = job["training_config"]
    inputs = config.get("executor_inputs", {})

    def checksum(item):
        if isinstance(item, list):
            return [checksum(entry) for entry in item]
        return item.get("sha256")

    value = [job["method"], job.get("runner_profile"), config.get("executor_operation"),
             config.get("executor_parameters"), {k: checksum(v) for k, v in inputs.items()}]
    if "executor_manifest" not in config:
        from synchronous_lora import fingerprint
        for key in ("base_model_path", "dataset_source"):
            if job.get(key):
                value.append(fingerprint(Path(job[key])))
    return hashlib.sha256(json.dumps(value, sort_keys=True).encode()).hexdigest()


def workers_running(processes):
    # Poll every rank. The primary can be waiting for a worker that has exited.
    codes = [process.poll() for process in processes]
    for index, code in enumerate(codes):
        if code:
            raise RuntimeError(f"local training worker {index} failed with status {code}")
    return None in codes


def launch(job, progress):
    validate(job)
    group = job["training_group"]
    devices = job["training_config"]["gpu_ids"]
    processes, paths = [], []
    began = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="naim-ranks-") as directory:
        try:
            digest = identity(job) if group["mode"] == "joint" else ""
            for local in range(len(devices)):
                item = describe(job, local)
                rank = group["rank_offset"] + local
                target = Path(directory) / f"{rank}.json"
                resume = item["training_config"].get("resume_from_checkpoint")
                identity_key = digest
                if digest and resume:
                    state = json.loads((Path(resume) / "trainer_state.json").read_text())
                    identity_key += ":" + str(state["global_step"])
                env = dict(os.environ, NAIM_GROUP_RANK=str(rank), NAIM_GROUP_WORK=directory,
                           NAIM_GROUP_SPEC=str(target), NAIM_GROUP_DIGEST=identity_key)
                key = "ROCR_VISIBLE_DEVICES" if job.get("training_gpu_backend") == "rocm" else "CUDA_VISIBLE_DEVICES"
                env[key] = str(local)
                atomic_json(target, item)
                paths.append(Path(item["output_root"]))
                processes.append(subprocess.Popen(
                    [sys.executable, "-B", str(Path(__file__).with_name("runner.py")), "--job-file", str(target)],
                    env=env))
            while workers_running(processes):
                if progress.should_stop():
                    for root in paths[1:]:
                        atomic_json(root / "control.json", {"action": "stop", "assignment_id": job["assignment_id"],
                                                            "reason": progress.stop_reason})
                time.sleep(.2)
        finally:
            for process in processes:
                if process.poll() is None:
                    process.terminate()
            for process in processes:
                try:
                    process.wait(5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
        if group["mode"] == "joint" and not progress.stop_reason:
            for local in range(len(devices)):
                if not (Path(directory) / f"{group['rank_offset'] + local}.finished").exists():
                    raise RuntimeError("training method did not complete group synchronization")
    assignment = job["assignment_id"]
    reports = [json.loads(worker_report_path(root, assignment).read_text()) for root in paths]
    if any(r["status"] not in ("completed", "stopped", "finalizing") for r in reports):
        raise RuntimeError("a local rank did not produce a valid result")
    report = reports[0]
    for checkpoint in report.get("checkpoints", []):
        name = Path(checkpoint["path"]).name
        if not all(any(c.get("resumable") and (group["mode"] == "independent" or Path(c["path"]).name == name)
                       for c in r.get("checkpoints", [])) for r in reports):
            checkpoint["resumable"] = False
    if report["status"] == "completed" and any(r["status"] != "completed" for r in reports):
        report["status"] = "stopped"
    report.update(gpu_count=len(devices), world_size=group["world_size"],
                  elapsed_seconds=round(time.monotonic() - began, 3),
                  training_workers=[{"rank": group["rank_offset"] + i, "gpu_id": gpu,
                                     "output_root": str(paths[i]), "status": reports[i]["status"]}
                                    for i, gpu in enumerate(devices)])
    atomic_json(paths[0] / "training-report.json", report)
    atomic_json(paths[0] / "reports" / f"assignment-{job['assignment_id']}.json", report)

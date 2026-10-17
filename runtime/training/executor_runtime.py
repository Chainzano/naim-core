"""Run a registered immutable executor and validate its typed result."""
import json
import codecs
import os
from pathlib import Path
import signal
import subprocess
import time

from progress import atomic_json


SCHEMA = Path(__file__).parent / "contracts/executor.schema.json"


class ConsoleProgress:
    """Forward library output as it arrives, including split UTF-8 writes."""
    def __init__(self, path, progress, offset=0):
        self.path, self.progress, self.offset = path, progress, offset
        self.decoder = codecs.getincrementaldecoder("utf-8")("replace")
        self.pending = ""

    def poll(self, final=False):
        with self.path.open("rb") as source:
            source.seek(self.offset)
            while True:
                block = source.read(128 * 1024)
                self.offset += len(block)
                self.pending += self.decoder.decode(block, final=final and not block)
                lines = self.pending.splitlines(keepends=True)
                self.pending = ""
                if lines and not lines[-1].endswith(("\n", "\r")):
                    self.pending = lines.pop()
                while len(self.pending) > 8192:
                    lines.append(self.pending[:8192])
                    self.pending = self.pending[8192:]
                for line in lines:
                    text = line.rstrip("\r\n")
                    if text:
                        self.progress.emit("logs", level="info", source="executor-console", message=text[:8192])
                if not final or not block:
                    break
        if final and self.pending:
            self.progress.emit("logs", level="info", source="executor-console", message=self.pending[:8192])
            self.pending = ""


def validate_manifest(manifest):
    from jsonschema import Draft7Validator
    Draft7Validator(json.loads(SCHEMA.read_text())).validate(manifest)
    ids = [operation["id"] for operation in manifest["operations"]]
    if len(ids) != len(set(ids)):
        raise ValueError("executor operation IDs must be distinct")
    def local_schema(value):
        if isinstance(value, dict):
            for key, item in value.items():
                if key == "$ref" and (not isinstance(item, str) or not item.startswith("#/")):
                    raise ValueError("parameter schemas must use local references")
                local_schema(item)
        elif isinstance(value, list):
            for item in value: local_schema(item)
    for operation in manifest["operations"]:
        local_schema(operation["parameters"])
        Draft7Validator.check_schema(operation["parameters"])
        for direction in ["inputs", "outputs"]:
            keys = [port["key"] for port in operation[direction]]
            if len(keys) != len(set(keys)) or "after" in keys:
                raise ValueError("executor ports must be distinct and must not use after")
    return manifest


def operation_for(manifest, name):
    return next(operation for operation in manifest["operations"] if operation["id"] == name)


def validate_result(value, operation, output_root, inputs):
    from executor_sdk import artifact, checksum
    from artifact_contract import validate_port
    if value.get("schema_version") != 1 or not isinstance(value.get("outputs"), dict):
        raise ValueError("executor must return versioned typed outputs")
    json.dumps(value, allow_nan=False)
    ports = {port["key"]: port for port in operation["outputs"]}
    if set(value["outputs"]) != set(ports):
        raise ValueError("executor outputs do not match its declared ports")
    root = Path(output_root).resolve()
    for key, output in value["outputs"].items():
        validate_port(output, ports[key])
        if "path" in output:
            path = Path(output["path"]).resolve(strict=True)
            if path == root or not path.is_relative_to(root):
                raise ValueError("executor output must be inside its assignment directory")
            measured = artifact(output["kind"], path)
            if "sha256" in output and output["sha256"] != measured["sha256"]:
                raise ValueError("executor output file checksums changed")
            output.update(measured)
            manifest_path = root / "manifests" / (key + "-" + measured["sha256"] + ".json")
            # Preserve format, columns, splits and provenance in the checked
            # manifest. File hashes alone do not describe a usable dataset.
            atomic_json(manifest_path, output)
            output["manifest_path"] = str(manifest_path)
            output["manifest_relative_path"] = manifest_path.relative_to(root).as_posix()
            output["manifest_sha256"] = checksum(manifest_path)
            output["file_count"] = len(measured["files"])
            output["size_bytes"] = sum(entry["size_bytes"] for entry in measured["files"])
            output.pop("files", None)
        elif output["kind"] in {"model", "dataset", "checkpoint", "cache", "media"}:
            raise ValueError("file artifacts must include an existing path")
    return value


def run(job, progress):
    from jsonschema import Draft7Validator, FormatChecker
    config = job["training_config"]
    manifest = validate_manifest(config["executor_manifest"])
    operation = operation_for(manifest, config["executor_operation"])
    parameters = config["executor_parameters"]
    Draft7Validator(operation["parameters"], format_checker=FormatChecker()).validate(parameters)
    if operation["resources"]["gpu"]:
        import torch
        if not config.get("gpu_ids") or not torch.cuda.is_available():
            raise ValueError("executor model computation requires selected CUDA devices")
    elif config.get("gpu_ids"):
        raise ValueError("file-only executor operations must not allocate GPUs")
    inputs = config.get("executor_inputs", {})
    from artifact_contract import validate_port
    for port in operation["inputs"]:
        if port.get("required", True) and port["key"] not in inputs:
            raise ValueError("missing executor input: " + port["key"])
        if port["key"] in inputs:
            validate_port(inputs[port["key"]], port)
    root = Path(job["output_root"])
    request_file = root / "executor-request.json"
    result_file = root / "executor-result.json"
    # Never accept a stale result from an interrupted invocation.
    if result_file.exists():
        raise ValueError("executor result already exists; recover the saved attempt")
    atomic_json(request_file, {"schema_version": 1, "operation": operation["id"],
                              "started_monotonic": progress.started,
                              "parameters": parameters, "inputs": inputs,
                              "output_root": str(root), "job_id": job["job_id"],
                              "resources": {"gpu_ids": config.get("gpu_ids", []), "image": manifest["image"]},
                              "assignment_id": job["assignment_id"]})
    environment = {**os.environ, "PYTHONUNBUFFERED": "1", "PYTHONPATH": str(Path(__file__).parent.resolve()) + os.pathsep + os.environ.get("PYTHONPATH", ""),
                   "NAIM_EXECUTOR_REQUEST": str(request_file),
                   "NAIM_EXECUTOR_RESULT": str(result_file), "NAIM_EXECUTOR_OUTPUT": str(root),
                   "NAIM_EXECUTOR_ASSIGNMENT": str(job["assignment_id"]),
                   "NAIM_TRAINING_JOB_ID": job["job_id"], "NAIM_EXECUTOR_NODE": job.get("node_name", "")}
    progress.emit("events", phase="executor-starting", executor_id=manifest["id"],
                  executor_version=manifest["version"], operation=operation["id"])
    with (root / "executor-console.log").open("ab", buffering=0) as console:
        output = ConsoleProgress(root / "executor-console.log", progress, console.tell())
        process = subprocess.Popen(operation["entrypoint"], env=environment, stdout=console,
                                   stderr=subprocess.STDOUT, start_new_session=True)
        try:
            last_heartbeat = 0.0
            while process.poll() is None:
                output.poll()
                now = time.monotonic()
                if now - last_heartbeat >= 2:
                    progress.emit("events", phase="executor-running", operation=operation["id"])
                    last_heartbeat = now
                if progress.should_stop():
                    atomic_json(root / "control.json", {"action": "stop", "assignment_id": job["assignment_id"]})
                    process.send_signal(signal.SIGTERM)
                    try:
                        process.wait(timeout=10)
                    except subprocess.TimeoutExpired:
                        os.killpg(process.pid, signal.SIGKILL)
                        process.wait()
                    break
                time.sleep(.25)
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
            output.poll(final=True)
    if progress.stop_reason and not result_file.is_file():
        progress.report("stopped", executor_id=manifest["id"], operation=operation["id"])
        return
    if process.returncode and not progress.stop_reason:
        raise RuntimeError(f"executor {manifest['id']}/{operation['id']} exited with code {process.returncode}; inspect executor-console.log")
    value = validate_result(json.loads(result_file.read_text()), operation, root, inputs)
    progress.report("stopped" if progress.stop_reason else "completed",
                    **{key: item for key, item in value.items() if key not in {"status", "elapsed_seconds", "gpu_count", "job_id", "assignment_id", "stop_reason", "executor_id", "executor_version", "executor_image", "world_size", "gpu_budget_used_hours", "dry_run", "compute_status"}},
                    executor_id=manifest["id"], executor_version=manifest["version"],
                    executor_image=manifest["image"])

"""Run a registered immutable executor and validate its typed result."""
import json
import codecs
import os
from pathlib import Path
import signal
import subprocess
import time

from progress import FinalizationProgress, atomic_json


SCHEMA = Path(__file__).parent / "contracts/executor.schema.json"


def finalization_deadline(job, operation, started):
    """Reserve native save time inside the original GPU execution window."""
    if not operation["resources"]["gpu"]:
        return None
    checkpoint = any(port["type"] == "checkpoint" for port in operation["outputs"])
    ends = []
    limit = float(job["training_config"].get("max_runtime_seconds", 0))
    if not checkpoint and limit <= 0:
        return None
    if limit > 0:
        ends.append(started + limit)
    lease = job.get("gpu_lease_deadline_monotonic_ms")
    if isinstance(lease, int) and not isinstance(lease, bool) and lease > 0:
        ends.append(lease / 1000)
    if not ends:
        return None
    end = min(ends)
    reserve = min(120.0 if checkpoint else 30.0, max(0.0, end - started) / 2)
    return end - reserve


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
        if "native_source_parameter" in operation:
            selector = operation["native_source_parameter"]
            if operation["resources"]["gpu"] or operation["parameters"]["properties"].get(selector, {}).get("type") != "string":
                raise ValueError("native source adoption needs a source selector and file-only operation")
        for direction in ["inputs", "outputs"]:
            keys = [port["key"] for port in operation[direction]]
            if len(keys) != len(set(keys)) or "after" in keys:
                raise ValueError("executor ports must be distinct and must not use after")
            if direction == "outputs" and any(port.get("multiple", False) for port in operation[direction]):
                raise ValueError("an executor output must produce one descriptor")
    return manifest


def operation_for(manifest, name):
    return next(operation for operation in manifest["operations"] if operation["id"] == name)


def validate_result(value, operation, output_root, inputs, *, checkpoint_only=False, progress=None):
    from executor_sdk import artifact, checksum
    from artifact_contract import manifest_document, validate_descriptor_metadata, validate_port
    if value.get("schema_version") != 1 or not isinstance(value.get("outputs"), dict):
        raise ValueError("executor must return versioned typed outputs")
    json.dumps(value, allow_nan=False)
    ports = {port["key"]: port for port in operation["outputs"]}
    if checkpoint_only:
        ports = {key: port for key, port in ports.items() if port["type"] == "checkpoint"}
        if not value["outputs"] or any(item.get("recovery_mode") != "full_state"
                                       for item in value["outputs"].values()):
            raise ValueError("failed attempts may recover complete checkpoint outputs only")
    required = set() if checkpoint_only else {key for key, port in ports.items() if port.get("required", True)}
    if not required.issubset(value["outputs"]) or set(value["outputs"]) - set(ports):
        raise ValueError("executor outputs do not match its declared ports")
    root = Path(output_root).resolve()
    for key, output in value["outputs"].items():
        validate_port(output, ports[key])
        if "path" in output:
            path = Path(output["path"]).resolve(strict=True)
            if path == root or not path.is_relative_to(root):
                raise ValueError("executor output must be inside its assignment directory")
            measured = artifact(output["kind"], path, format=output.get("format", ""),
                                dependencies=output.get("dependencies", []), progress=progress)
            if "sha256" in output and output["sha256"] != measured["sha256"]:
                raise ValueError("executor output file checksums changed")
            output.update(measured)
            manifest_path = root / "manifests" / (key + "-" + measured["sha256"] + ".json")
            # Preserve format, columns, splits and provenance in the checked
            # manifest. File hashes alone do not describe a usable dataset.
            atomic_json(manifest_path, manifest_document(output))
            output["manifest_path"] = str(manifest_path)
            output["manifest_relative_path"] = manifest_path.relative_to(root).as_posix()
            output["manifest_sha256"] = checksum(manifest_path)
            output["file_count"] = len(measured["files"])
            output["size_bytes"] = sum(entry["size_bytes"] for entry in measured["files"])
            output.pop("files", None)
        elif output["kind"] in {"model", "dataset", "checkpoint", "cache", "media"}:
            raise ValueError("file artifacts must include an existing path")
    # A copy can change location only inside this assignment. Its measured
    # bytes and protected metadata must retain a checked input identity.
    value.pop("materialized_replicas", None)
    known, known_locations = {}, {}
    def remember(item, trusted_bindings=True):
        if isinstance(item, list):
            for child in item: remember(child, trusted_bindings)
            return
        if not isinstance(item, dict) or "path" not in item or "sha256" not in item:
            return
        key = (item.get("kind"), item.get("format", ""), item["sha256"])
        location = str(Path(item["path"]).resolve())
        copies = known_locations.setdefault(key, {})
        if location in copies:
            return
        if key in known:
            validate_descriptor_metadata(known[key], item)
        else:
            known[key] = item
        copies[location] = item
        bindings = item.get("dependency_bindings", {})
        if not isinstance(bindings, dict):
            raise ValueError("artifact dependency bindings must be an object")
        if trusted_bindings:
            for child in bindings.values(): remember(child)
    for item in inputs.values(): remember(item)
    for item in value["outputs"].values(): remember(item, False)
    from artifact_transfer import verify
    output_paths = {Path(item["path"]).resolve() for item in value["outputs"].values() if "path" in item}
    copies, visits, checked = {}, 0, set()

    def bind(reference, candidate=None, ancestors=()):
        nonlocal visits
        visits += 1
        key = (reference["kind"], reference["format"], reference["sha256"])
        if key not in known:
            raise ValueError("output dependency must reference a checked input or declared output")
        if key in ancestors or len(ancestors) >= 32 or visits > 4096:
            raise ValueError("artifact dependency graph is cyclic or too large")
        expected = known[key]
        candidate = candidate if candidate is not None else expected
        expected = known_locations[key].get(str(Path(candidate["path"]).resolve()), expected)
        validate_descriptor_metadata(expected, candidate)
        path = Path(candidate["path"]).resolve(strict=True)
        original = Path(expected["path"]).resolve()
        copied = path != original
        if copied:
            if path == root or not path.is_relative_to(root):
                raise ValueError("dependency copies must stay inside their assignment directory")
            measured = artifact(reference["kind"], path, format=reference["format"],
                                dependencies=expected.get("dependencies", []), progress=progress)
            if measured["sha256"] != reference["sha256"]:
                raise ValueError("dependency copy differs from the checked input identity")
            bound = {**candidate, **measured}
            manifest_path = root / "manifests" / ("dependency-" + measured["sha256"] + ".json")
            atomic_json(manifest_path, manifest_document(bound))
            bound.update(manifest_path=str(manifest_path), manifest_relative_path=manifest_path.relative_to(root).as_posix(),
                         manifest_sha256=checksum(manifest_path), file_count=len(measured["files"]),
                         size_bytes=sum(entry["size_bytes"] for entry in measured["files"]))
        else:
            bound = dict(expected)
        provided = candidate.get("dependency_bindings", {})
        if not isinstance(provided, dict) or set(provided) != {item["key"] for item in bound.get("dependencies", [])}:
            raise ValueError("prepare every artifact dependency on the execution node before use")
        bound["dependency_bindings"] = {item["key"]: bind(item, provided[item["key"]], (*ancestors, key))
                                        for item in bound.get("dependencies", [])}
        verify(bound, progress, checked=checked)
        if path not in output_paths and path != root and path.is_relative_to(root):
            manifest = Path(bound["manifest_path"]).resolve(strict=True)
            if not manifest.is_relative_to(root):
                raise ValueError("a prepared input manifest must stay inside its assignment")
            bound["manifest_relative_path"] = manifest.relative_to(root).as_posix()
            bound.pop("files", None)
            copies[(bound["sha256"], str(path))] = bound
        return bound

    for output in value["outputs"].values():
        if "path" not in output:
            continue
        provided = output.get("dependency_bindings", {})
        if not isinstance(provided, dict):
            raise ValueError("artifact dependency bindings must be an object")
        if provided and set(provided) != {reference["key"] for reference in output.get("dependencies", [])}:
            raise ValueError("output dependency bindings must match its immutable references")
        bindings = {reference["key"]: bind(reference, provided.get(reference["key"]))
                    for reference in output.get("dependencies", [])}
        if bindings:
            output["dependency_bindings"] = bindings
        else:
            output.pop("dependency_bindings", None)
        verify(output, progress, checked=checked)
    # Host preparation can place checked inputs in this assignment before the
    # executor starts. Record those copies even for report-only operations.
    def record_owned(item):
        if isinstance(item, list):
            for child in item: record_owned(child)
        elif isinstance(item, dict) and "path" in item and Path(item["path"]).resolve().is_relative_to(root):
            bind({key: item.get(key, "") for key in ("kind", "format", "sha256")})
    for item in inputs.values(): record_owned(item)
    if copies:
        value["materialized_replicas"] = list(copies.values())
    return value


def checked_request(job):
    config = job["training_config"]
    manifest = validate_manifest(config["executor_manifest"])
    operation = operation_for(manifest, config["executor_operation"])
    request = json.loads((Path(job["output_root"]) / "executor-request.json").read_text())
    expected = {"schema_version": 1, "job_id": job["job_id"],
                "assignment_id": job["assignment_id"], "output_root": job["output_root"],
                "operation": operation["id"], "parameters": config["executor_parameters"],
                "inputs": config.get("executor_inputs", {}),
                "resources": {"image": manifest["image"], "gpu_ids": config.get("gpu_ids", [])}}
    expected["previous_output_root"] = config.get("previous_output_root")
    if "training_group" in job:
        expected["resources"]["gpu_ids"] = config["gpu_ids"][:1]
    if any(request.get(key) != item for key, item in expected.items()):
        raise ValueError("result verification request differs from its assigned work")
    return request, manifest, operation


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
    finish_at = finalization_deadline(job, operation, progress.started)
    atomic_json(request_file, {"schema_version": 1, "operation": operation["id"],
                              "started_monotonic": progress.started,
                              "execution_deadline_monotonic": finish_at,
                              "parameters": parameters, "inputs": inputs,
                              "native_source": config.get("native_source"),
                              "recovery_input": config.get("recovery_input"),
                              "previous_output_root": config.get("previous_output_root"),
                              "output_root": str(root), "job_id": job["job_id"],
                              "resources": {"gpu_ids": config.get("gpu_ids", []), "image": manifest["image"]},
                              "assignment_id": job["assignment_id"]})
    environment = {**os.environ, "PYTHONUNBUFFERED": "1", "PYTHONPATH": str(Path(__file__).parent.resolve()) + os.pathsep + os.environ.get("PYTHONPATH", ""),
                   "NAIM_EXECUTOR_REQUEST": str(request_file),
                   "NAIM_EXECUTOR_RESULT": str(result_file), "NAIM_EXECUTOR_OUTPUT": str(root),
                   "NAIM_EXECUTOR_ASSIGNMENT": str(job["assignment_id"]),
                   "NAIM_TRAINING_JOB_ID": job["job_id"], "NAIM_EXECUTOR_NODE": job.get("node_name", ""),
                   "NAIM_EXECUTOR_WORKSPACE_BYTES": str(config.get("min_free_disk_bytes", 0))}
    progress.emit("events", phase="executor-starting", executor_id=manifest["id"],
                  executor_version=manifest["version"], operation=operation["id"])
    with (root / "executor-console.log").open("ab", buffering=0) as console:
        output = ConsoleProgress(root / "executor-console.log", progress, console.tell())
        from group_optimizer import worker_command
        command = operation["entrypoint"]
        if manifest["id"] not in {"naim-diffusion", "naim-video"}:
            command = worker_command(command)
        process = subprocess.Popen(command, env=environment, stdout=console,
                                   stderr=subprocess.STDOUT, start_new_session=True)
        try:
            last_heartbeat = 0.0
            while process.poll() is None:
                output.poll()
                now = time.monotonic()
                if now - last_heartbeat >= 2:
                    progress.emit("events", phase="executor-running", operation=operation["id"])
                    last_heartbeat = now
                stop = progress.should_stop()
                if not stop and finish_at is not None and now >= finish_at:
                    reason = config.get("workflow_limit_reason", "time_limit")
                    progress.stop_reason = reason if reason in {"time_limit", "gpu_budget"} else "time_limit"
                    progress.emit("events", phase="executor-finalizing", operation=operation["id"],
                                  stop_reason=progress.stop_reason)
                    stop = True
                if stop:
                    control_path = root / "control.json"
                    control = json.loads(control_path.read_text()) if control_path.is_file() else {}
                    if control.get("action") != "stop" or control.get("assignment_id") != job["assignment_id"]:
                        atomic_json(control_path, {"action": "stop", "assignment_id": job["assignment_id"],
                            "reason": progress.stop_reason})
                    process.send_signal(signal.SIGTERM)
                    # Native saves can take more than ten seconds. The outer
                    # lease watchdog still enforces the original GPU deadline.
                    grace = 120.0
                    deadline = job.get("gpu_lease_deadline_monotonic_ms")
                    if isinstance(deadline, int) and not isinstance(deadline, bool):
                        grace = max(.1, min(grace, deadline / 1000 - time.monotonic() - 2))
                    try:
                        process.wait(timeout=grace)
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
        progress.report("failed", executor_id=manifest["id"], operation=operation["id"],
                        error_message="The executor stopped before result export. Recover a verified native checkpoint or start a new attempt.")
        return
    if process.returncode and not progress.stop_reason:
        raise RuntimeError(f"executor {manifest['id']}/{operation['id']} exited with code {process.returncode}; inspect executor-console.log")
    if (operation["resources"]["gpu"] and config.get("gpu_lease_id")
            and (not os.environ.get("NAIM_GROUP_SPEC") or
                 int(os.environ["NAIM_GROUP_RANK"]) == job["training_group"]["rank_offset"])):
        # The GPU process has exported its files. Release its lease before CPU
        # hashing, dependency checks and storage publication. This is not yet
        # a usable result and carries no unverified output descriptors.
        progress.report("finalizing", executor_id=manifest["id"],
                        executor_version=manifest["version"], executor_image=manifest["image"],
                        executor_exit_code=process.returncode)
        return
    verification = FinalizationProgress({**job, "training_config": {}})
    verification.started = progress.started
    verification.emit("events", phase="finalizing", operation=operation["id"], gpu_count=0)
    # A cooperative stop can export a complete result. Its existing stop must
    # not cancel the integrity checks required to retain that saved result.
    value = validate_result(json.loads(result_file.read_text()), operation, root, inputs,
                            progress=None if progress.stop_reason else verification)
    progress.report("stopped" if progress.stop_reason else "completed",
                    **{key: item for key, item in value.items() if key not in {"status", "elapsed_seconds", "gpu_count", "job_id", "assignment_id", "stop_reason", "executor_id", "executor_version", "executor_image", "world_size", "gpu_budget_used_hours", "dry_run", "compute_status", "storage_publication"}},
                    executor_id=manifest["id"], executor_version=manifest["version"],
                    executor_image=manifest["image"])

"""Check immutable file versions before GPU allocation and detect later changes."""
import hashlib
import json
import os
import time
from pathlib import Path

from progress import atomic_json


def verification_receipt(root, version, progress=None):
    directory = os.environ.get("NAIM_TRAINING_VERIFICATION_ROOT")
    if not directory and progress is not None:
        directory = progress.root / "input-verification"
    if not directory:
        return None
    identity = str(Path(root).resolve()) + "\0" + version
    return Path(directory) / (hashlib.sha256(identity.encode()).hexdigest() + ".json")


def verify_files(root, files, version, progress=None, *, verified_version=None):
    import fcntl
    root = Path(root).resolve()
    receipt = verification_receipt(root, version, progress)
    if receipt is None:
        return _verify_files(root, files, version, progress, None)
    receipt.parent.mkdir(parents=True, exist_ok=True)
    with receipt.with_suffix(".lock").open("a+") as lock:
        last_update = float("-inf")
        while True:
            if progress and progress.should_stop():
                raise InterruptedError("input verification lock wait stopped")
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | (fcntl.LOCK_NB if progress else 0))
                break
            except BlockingIOError:
                now = time.monotonic()
                if progress and now - last_update >= 2:
                    progress.emit("metrics", phase="waiting-input-verification",
                                  total_files=len(files), verification_version=version)
                    last_update = now
                time.sleep(.25)
        return _verify_files(root, files, version, progress, receipt, verified_version)


def _payload_stamp(stat):
    return (stat.st_dev, stat.st_ino, stat.st_size, stat.st_mtime_ns,
            stat.st_mode, stat.st_uid, stat.st_gid)


def _verify_file(root, entry, progress):
    # Shared cache copies are hard links. Releasing another copy changes ctime
    # and nlink without writing this payload. Require another complete hash
    # after that change; all other in-flight changes still fail closed.
    for attempt in range(3):
        if progress and progress.should_stop():
            raise InterruptedError("input verification stopped")
        path = (root / entry["path"]).resolve()
        if not path.is_relative_to(root) or not path.is_file():
            raise ValueError("input file leaves its version root or is missing")
        before = path.stat()
        if before.st_size != entry["size"]:
            raise ValueError("input file size changed: " + entry["path"])
        if progress and attempt:
            progress.emit("events", phase="verifying-inputs",
                          file=entry["path"], retry=attempt)
        digest = hashlib.sha256()
        with path.open("rb") as handle:
            while True:
                block = handle.read(8 * 1024 ** 2)
                if not block:
                    break
                if progress and progress.should_stop():
                    raise InterruptedError("input verification stopped")
                digest.update(block)
                if progress:
                    progress.verification_progress(path, handle.tell(), entry["size"])
        if digest.hexdigest() != entry["sha256"]:
            raise ValueError("input checksum mismatch: " + entry["path"])
        after = path.stat()
        if progress and progress.should_stop():
            raise InterruptedError("input verification stopped")
        if _payload_stamp(before) != _payload_stamp(after):
            raise ValueError("input changed during verification: " + entry["path"])
        if before.st_ctime_ns == after.st_ctime_ns and before.st_nlink == after.st_nlink:
            return after
        if before.st_nlink == after.st_nlink or attempt == 2:
            raise ValueError("input changed during verification: " + entry["path"])


def _verify_files(root, files, version, progress, receipt, verified_version=None):
    if progress and progress.should_stop():
        raise InterruptedError("input verification stopped")
    if not files:
        raise ValueError("input version has no file checksums")
    checked = []
    last_update = time.monotonic()
    for entry in files:
        path = (root / entry["path"]).resolve()
        if not path.is_relative_to(root) or not path.is_file():
            raise ValueError("input file leaves its version root or is missing")
        stat = path.stat()
        if "size_bytes" in entry and stat.st_size != entry["size_bytes"]:
            raise ValueError("input file size changed: " + entry["path"])
        checked.append({"path": entry["path"], "sha256": entry["sha256"],
                        "size": stat.st_size, "mtime": stat.st_mtime_ns,
                        "ctime": stat.st_ctime_ns, "inode": stat.st_ino})
        if progress and time.monotonic() - last_update >= 2:
            if progress.should_stop():
                raise InterruptedError("input metadata verification stopped")
            progress.emit("metrics", phase="checking-input-metadata",
                          checked_files=len(checked), total_files=len(files))
            last_update = time.monotonic()
    state = {"root": str(root), "version": version, "files": checked}
    cached_entries = {}
    if receipt and receipt.is_file():
        try:
            previous = json.loads(receipt.read_text())
            if previous == state:
                if progress:
                    progress.emit("metrics", phase="verified-inputs", verification_reused=True,
                                  checked_files=len(checked), total_files=len(files),
                                  reused_files=len(checked), hashed_files=0)
                return
            if previous["root"] == str(root) and previous["version"] == version:
                cached_entries = {entry["path"]: entry for entry in previous["files"]}
        except (OSError, ValueError, KeyError, TypeError):
            pass
    # A native cache manifest can name a subset of an already checked artifact.
    # Reuse hashes only when the expected hashes and every current file stamp
    # match that external receipt. Missing or changed evidence requires hashing.
    source_entries = {}
    if receipt and verified_version and verified_version != version:
        source = verification_receipt(root, verified_version, progress)
        try:
            previous = json.loads(source.read_text())
            if previous["root"] == str(root) and previous["version"] == verified_version:
                source_entries = {entry["path"]: entry for entry in previous["files"]}
        except (OSError, ValueError, KeyError, TypeError):
            pass
    reused = 0
    for entry in checked:
        # Keep the expected checksum and every recorded stamp in the match.
        # One changed link must not require reading every unchanged payload.
        if cached_entries.get(entry["path"]) == entry or source_entries.get(entry["path"]) == entry:
            reused += 1
            continue
        stat = _verify_file(root, entry, progress)
        entry.update(mtime=stat.st_mtime_ns, ctime=stat.st_ctime_ns, inode=stat.st_ino)
    if receipt:
        atomic_json(receipt, state)
    if progress:
        progress.emit("metrics", phase="verified-inputs", verification_reused=reused == len(checked),
                      checked_files=len(checked), total_files=len(files),
                      reused_files=reused, hashed_files=len(checked) - reused)


def artifact_fields(source):
    excluded = {"status", "job_id", "assignment_id", "dry_run", "elapsed_seconds", "gpu_count", "world_size", "stop_reason", "checkpoints", "gpu_budget_used_hours", "compute_status", "error_message"}
    return {key: value for key, value in source.items() if key not in excluded}


def prepare_inputs(job, progress):
    from speech_dataset import materialize
    config = job["training_config"]
    if config.get("workflow_model"):
        prepare_model(job, progress)
        return
    caches = config.get("feature_cache_paths") or ([config["feature_cache_path"]] if config.get("feature_cache_path") else [])
    for value in caches:
        root = Path(value)
        manifest = root / "feature-cache.json"
        if not manifest.is_file():
            raise ValueError("Restore the published feature cache on the compute node before retrying: " + str(root))
        report = json.loads(manifest.read_text())
        verify_files(root, report["files"], hashlib.sha256(manifest.read_bytes()).hexdigest(), progress)
    materialize(job, progress)
    source = config["workflow_dataset"]
    report = {**artifact_fields(source), "verified_node": job["node_name"], "input_preparation": True}
    progress.report("stopped" if progress.stop_reason else "completed", **report)


def prepare_model(job, progress):
    import tarfile
    from speech_dataset import digest
    config = job["training_config"]
    root = Path(config["model_cache_root"]).resolve()
    reference = config["model_artifact"]
    archive = root / "model.tar"
    if digest(archive, progress=progress) != reference["archive_sha256"]:
        raise ValueError("model transfer archive checksum mismatch")
    target = root / "prepared"
    if not target.is_dir():
        staging = root / "prepared.partial"
        staging.mkdir(exist_ok=True)
        with tarfile.open(archive, "r:") as source:
            for member in source:
                if progress.should_stop():
                    raise InterruptedError("model transfer stopped")
                relative = Path(member.name)
                if relative.is_absolute() or ".." in relative.parts or (not member.isfile() and not member.isdir()):
                    raise ValueError("unsafe model archive entry")
                destination = staging / relative
                if member.isdir():
                    destination.mkdir(parents=True, exist_ok=True)
                    continue
                destination.parent.mkdir(parents=True, exist_ok=True)
                with source.extractfile(member) as reader, destination.open("wb") as writer:
                    import shutil
                    shutil.copyfileobj(reader, writer)
        staging.replace(target)
    subdir = Path(config["workflow_model"]["artifact_relative_path"])
    model_path = (target / subdir).resolve()
    if not model_path.is_relative_to(target) or not model_path.is_dir():
        raise ValueError("the selected model directory is missing from its archive")
    report = {**artifact_fields(config["workflow_model"]), "node_name": job["node_name"], "model_path": str(model_path), "verified_node": job["node_name"]}
    progress.report("completed", **report)

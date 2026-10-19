"""Record completed local state without hashing checkpoints during GPU work."""
import json
import os
from pathlib import Path

from progress import atomic_json


def file_state(path, hashed_paths=()):
    root = Path(path).resolve(strict=True)
    records = []
    for file in sorted(root.rglob("*")):
        if file.is_symlink():
            raise ValueError("native checkpoint state must not contain symbolic links")
        if not file.is_file():
            if not file.is_dir():
                raise ValueError("native checkpoint state contains a special file")
            continue
        stat = file.stat()
        relative = file.relative_to(root).as_posix()
        record = {"path": relative, "size": stat.st_size, "mtime_ns": stat.st_mtime_ns,
                  "inode": stat.st_ino, "device": stat.st_dev}
        if stat.st_nlink > 1 or relative in hashed_paths:
            # Adding or removing a link changes ctime without changing bytes.
            # Shared immutable state therefore needs a content check.
            from executor_sdk import checksum
            record["sha256"] = checksum(file)
        else:
            record["ctime_ns"] = stat.st_ctime_ns
        records.append(record)
    if not records:
        raise ValueError("native checkpoint state is empty")
    return records


def write_catalog(value, record):
    root = Path(value["output_root"]).resolve(strict=True)
    checkpoint = Path(record["path"]).resolve(strict=True)
    if checkpoint == root or not checkpoint.is_relative_to(root):
        raise ValueError("native checkpoint state must stay inside its assignment")
    marker = json.loads((checkpoint / "naim-training-state.json").read_text())
    from training_checkpoint import context
    if (type(record.get("step")) is not int or record["step"] < 1 or
            marker.get("mode") != "full_state" or marker.get("step") != record["step"] or
            marker.get("context") != context(value, record["framework"])):
        raise ValueError("native checkpoint completion differs from its training context")
    # Native writers have closed the state files. Confirm their bytes before the
    # completion record can survive a worker or machine restart.
    files = file_state(checkpoint)
    directories = {checkpoint}
    for item in files:
        file = checkpoint / item["path"]
        descriptor = os.open(file, os.O_RDONLY | os.O_NOFOLLOW)
        try:
            os.fsync(descriptor)
        finally:
            os.close(descriptor)
        directories.update(parent for parent in file.parents if parent == checkpoint or parent.is_relative_to(checkpoint))
    for directory in sorted(directories):
        descriptor = os.open(directory, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
        try:
            os.fsync(descriptor)
        finally:
            os.close(descriptor)
    catalog = root / "checkpoint-catalog.json"
    atomic_json(catalog, {**record, "file_state": file_state(checkpoint)})
    for path, flags in [(catalog, os.O_RDONLY | os.O_NOFOLLOW),
                        (root, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)]:
        descriptor = os.open(path, flags)
        try:
            os.fsync(descriptor)
        finally:
            os.close(descriptor)


def checked_catalog(value):
    root = Path(value["output_root"]).resolve(strict=True)
    path = root / "checkpoint-catalog.json"
    if not path.is_file():
        return None
    record = json.loads(path.read_text())
    checkpoint = Path(record["path"]).resolve(strict=True)
    if (record.get("schema_version") != 2 or checkpoint == root or
            not checkpoint.is_relative_to(root) or
            not isinstance(record.get("file_state"), list) or
            record["file_state"] != file_state(checkpoint, {
                item["path"] for item in record["file_state"] if "sha256" in item})):
        raise ValueError("native checkpoint files changed after their completed save")
    marker = json.loads((checkpoint / "naim-training-state.json").read_text())
    from training_checkpoint import context
    if (type(record.get("step")) is not int or record["step"] < 1 or
            marker.get("mode") != "full_state" or marker.get("step") != record["step"] or
            marker.get("context") != context(value, record["framework"])):
        raise ValueError("native checkpoint context differs from its original assignment")
    return record

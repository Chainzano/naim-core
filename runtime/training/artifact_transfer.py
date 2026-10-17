"""Materialize a checked artifact without allocating model compute."""
import json
import os
from pathlib import Path
import shutil
import tarfile

from executor_sdk import artifact_manifest, checksum, emit, stopped


def safe_relative(value):
    path = Path(value)
    if path.is_absolute() or ".." in path.parts:
        raise ValueError("artifact archive paths must be relative and contained")
    return path


def verify(value, progress=None):
    value = artifact_manifest(value)
    import hashlib
    from input_verification import verify_files
    identity = hashlib.sha256(json.dumps(value["files"], sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    if identity != value["sha256"]:
        raise ValueError("input artifact manifest identity changed")
    root = Path(value["path"])
    if root.is_symlink(): raise ValueError("input artifact root must not be a link")
    paths = [root] if root.is_file() else list(root.rglob("*"))
    if any(path.is_symlink() for path in paths):
        raise ValueError("input artifact must not contain links")
    actual = {path.name if root.is_file() else path.relative_to(root).as_posix() for path in paths if path.is_file()}
    if actual != {entry["path"] for entry in value["files"]}:
        raise ValueError("input artifact file set changed")
    verify_files(root.parent if root.is_file() else root, value["files"], identity, progress)
    return value


def materialize(value, output_root):
    root = Path(output_root)
    root.mkdir(parents=True)
    transfer = value.get("transfer")
    if transfer:
        archive = Path(transfer["archive_path"])
        if checksum(archive) != transfer["archive_sha256"]:
            raise ValueError("artifact transfer archive checksum mismatch")
        relative = safe_relative(value["artifact_relative_path"])
        if not relative.parts:
            raise ValueError("select a concrete artifact inside the output archive")
        count = 0
        with tarfile.open(archive, "r:*") as source:
            manifest_relative = value.get("manifest_relative_path")
            if manifest_relative:
                wanted = safe_relative(manifest_relative).as_posix()
                member = next((entry for entry in source.getmembers() if Path(entry.name).as_posix() == wanted), None)
                if member is None or not member.isfile():
                    raise ValueError("artifact manifest is missing from its archive")
                payload = source.extractfile(member).read()
                import hashlib
                if hashlib.sha256(payload).hexdigest() != value["manifest_sha256"]:
                    raise ValueError("artifact manifest checksum mismatch")
                document = json.loads(payload)
                if document.get("sha256") != value["sha256"]:
                    raise ValueError("artifact manifest identity mismatch")
                from artifact_contract import validate_descriptor_metadata
                validate_descriptor_metadata(document, value)
                value = {**value, "files": document["files"]}
        with tarfile.open(archive, "r:*") as source:
            for entry in source:
                if stopped():
                    raise InterruptedError("artifact transfer stopped")
                path = safe_relative(entry.name)
                if not entry.isfile() and not entry.isdir():
                    raise ValueError("artifact archives must not contain links or special files")
                if path != relative and relative not in path.parents:
                    continue
                target_relative = path.relative_to(relative)
                if entry.isfile() and not target_relative.parts:
                    target_relative = Path(value["files"][0]["path"])
                target = root / target_relative
                if entry.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                    continue
                target.parent.mkdir(parents=True, exist_ok=True)
                with source.extractfile(entry) as reader, target.open("wb") as writer:
                    shutil.copyfileobj(reader, writer, 8 * 1024 * 1024)
                count += 1
                emit("metrics", phase="extracting-artifact", prepared_files=count)
    else:
        value = artifact_manifest(value)
        verify(value)
        source = Path(value["path"])
        for entry in value["files"]:
            if stopped():
                raise InterruptedError("artifact transfer stopped")
            relative = safe_relative(entry["path"])
            origin = source / relative if source.is_dir() else source
            target = root / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            try:
                os.link(origin, target)
            except OSError:
                shutil.copyfile(origin, target)
    output = {**{key: item for key, item in value.items() if key != "transfer"},
              "path": str(root.resolve()), "verified_node": os.environ.get("NAIM_EXECUTOR_NODE", "")}
    # The checked source manifest describes the exact expected file set. Reuse
    # the native verification receipts so later GPU actions only check stats
    # when these immutable files have not changed.
    verify(output)
    return output

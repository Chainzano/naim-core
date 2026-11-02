"""Materialize a checked artifact without allocating model compute."""
import hashlib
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


def verify_selected(value, files, progress=None):
    """Verify declared files against the full immutable manifest, without media dependencies."""
    from artifact_identity import relative_path, validate_identity
    from input_verification import verify_files
    value = artifact_manifest(value)
    validate_identity(value)
    if not isinstance(files, (list, tuple)) or not files:
        raise ValueError("select nonempty metadata file names")
    names = [relative_path(name) for name in files]
    if len(set(names)) != len(names):
        raise ValueError("selected metadata files must be distinct")
    entries = {entry["path"]: entry for entry in value["files"]}
    if set(names) - set(entries):
        raise ValueError("selected metadata file is outside the immutable manifest")
    root = Path(value["path"])
    if root.is_symlink() or not root.is_dir():
        raise ValueError("metadata input must be a directory without a root link")
    for name in names:
        path = root
        for part in Path(name).parts:
            path = path / part
            if path.is_symlink():
                raise ValueError("selected metadata files must not contain links")
    scope = hashlib.sha256(json.dumps(sorted(names), separators=(",", ":")).encode()).hexdigest()
    verify_files(root, [entries[name] for name in sorted(names)],
                 value["sha256"] + ":files:" + scope, progress, verified_version=value["sha256"])
    return value


def verify(value, progress=None, *, _files_only=False, checked=None):
    """Check each payload once per call and every dependency binding per edge."""
    from artifact_identity import validate_identity
    from input_verification import verify_files
    value = artifact_manifest(value)
    pending = [(value, ())]
    checked = set() if checked is None else checked
    while pending:
        current, ancestors = pending.pop()
        current = artifact_manifest(current)
        validate_identity(current)
        identity = current["sha256"]
        if identity in ancestors or len(ancestors) >= 32:
            raise ValueError("artifact dependencies contain a cycle or exceed 32 levels")
        if progress and progress.should_stop():
            raise InterruptedError("artifact verification stopped")
        root = Path(current["path"])
        if root.is_symlink():
            raise ValueError("input artifact root must not be a link")
        key = (str(root.resolve()), identity)
        if key not in checked:
            is_file = root.is_file()
            paths = [root] if is_file else list(root.rglob("*"))
            if any(path.is_symlink() for path in paths):
                raise ValueError("input artifact must not contain links")
            actual = {path.name if is_file else path.relative_to(root).as_posix() for path in paths if path.is_file()}
            if actual != {entry["path"] for entry in current["files"]}:
                raise ValueError("input artifact file set changed")
            verify_files(root.parent if is_file else root, current["files"], identity, progress)
            checked.add(key)
        if _files_only:
            continue
        bindings = current.get("dependency_bindings", {})
        references = current.get("dependencies", [])
        if not isinstance(bindings, dict) or set(bindings) != {item["key"] for item in references}:
            raise ValueError("prepare every artifact dependency on the execution node before use")
        children = []
        for reference in references:
            selected = bindings[reference["key"]]
            if not isinstance(selected, dict) or any(selected.get(key, "") != reference[key] for key in ["kind", "format", "sha256"]):
                raise ValueError("artifact dependency binding differs from its immutable reference")
            children.append((selected, (*ancestors, identity)))
        pending.extend(reversed(children))
    return value


def _materialize_files(value, output_root, progress=None, checked=None):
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
        from artifact_identity import validate_identity
        validate_identity(value)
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
        verify(value, progress, _files_only=True, checked=checked)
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
            except OSError as error:
                raise ValueError("prepare checked input views inside the assignment before materialization; "
                                 "a failed hard link must not create a full payload copy") from error
    payload = root / value["files"][0]["path"] if value.get("path_kind") == "file" else root
    output = {**{key: item for key, item in value.items() if key != "transfer"},
              "path": str(payload.resolve()), "verified_node": os.environ.get("NAIM_EXECUTOR_NODE", "")}
    # The checked source manifest describes the exact expected file set. Reuse
    # the native verification receipts so later GPU actions only check stats
    # when these immutable files have not changed.
    return output


def materialize(value, output_root, progress=None):
    """Prepare dependency copies beside the payload, preserving its identity."""
    dependency_root = Path(output_root).parent / "dependencies"
    prepared = {}
    checked_payloads = set()

    def prepare(item, target, ancestors=(), copy_current=False):
        identity = item["sha256"]
        if identity in ancestors or len(ancestors) >= 32:
            raise ValueError("artifact dependencies contain a cycle or exceed 32 levels")
        if identity in prepared:
            return prepared[identity]
        assignment = os.environ.get("NAIM_EXECUTOR_OUTPUT")
        owned = assignment and Path(item["path"]).resolve().is_relative_to(Path(assignment).resolve())
        if item.get("transfer") or (copy_current and not owned):
            output = _materialize_files(item, target, progress, checked_payloads)
        else:
            output = dict(artifact_manifest(item))
            verify(output, progress, _files_only=True, checked=checked_payloads)
        bindings = output.get("dependency_bindings", {})
        references = output.get("dependencies", [])
        if not isinstance(bindings, dict) or set(bindings) != {reference["key"] for reference in references}:
            raise ValueError("prepare every artifact dependency on the execution node before use")
        checked = {}
        for reference in references:
            child = bindings[reference["key"]]
            if any(child.get(key, "") != reference[key] for key in ("kind", "format", "sha256")):
                raise ValueError("artifact dependency binding differs from its immutable reference")
            checked[reference["key"]] = prepare(child, dependency_root / reference["sha256"], (*ancestors, identity))
        output["dependency_bindings"] = checked
        verify(output, progress, checked=checked_payloads)
        prepared[identity] = output
        return output

    return prepare(value, Path(output_root), copy_current=True)

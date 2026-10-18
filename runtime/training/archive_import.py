"""Restore checked file packages without model computation or host path guesses."""
from collections import Counter
import hashlib
import json
from pathlib import Path
import shutil
import tarfile
import time

from artifact_transfer import safe_relative
from executor_sdk import artifact, checksum, emit, stopped
from progress import atomic_json


def restore(parameters, output_root):
    archive = Path(parameters["archive_path"])
    if archive.is_symlink() or not archive.is_file():
        raise ValueError("select a regular package file on its storage node")
    before = archive.stat()
    digest = hashlib.sha256()
    next_update = 0
    with archive.open("rb") as reader:
        while block := reader.read(8 * 1024 * 1024):
            if stopped(): raise InterruptedError("package import stopped")
            digest.update(block)
            if time.monotonic() >= next_update:
                emit("metrics", phase="checking-package", verified_bytes=reader.tell(), total_bytes=before.st_size)
                next_update = time.monotonic() + 1
    if digest.hexdigest() != parameters["archive_sha256"]:
        raise ValueError("the saved package checksum does not match")
    member_root = safe_relative(parameters.get("member_root", ""))
    target = Path(output_root) / "restored"
    target.mkdir(parents=True)
    selected, names, expanded = set(), set(), 0
    # Inspect every header before any extraction, including unselected entries.
    with tarfile.open(archive, "r:*") as source:
        for member in source:
            if stopped(): raise InterruptedError("package import stopped")
            path = safe_relative(member.name)
            if not (member.isfile() or member.isdir()) or member.size < 0 or path in names:
                raise ValueError("package entries must be unique regular files or directories")
            names.add(path)
            if len(names) > 1000000:
                raise ValueError("the package contains too many entries")
            if member.isfile() and (path == member_root or member_root in path.parents):
                relative = path.relative_to(member_root)
                if not relative.parts:
                    raise ValueError("select a package directory, not one member file")
                selected.add(relative.as_posix()); expanded += member.size
    if not selected:
        raise ValueError("the selected directory is missing or empty in the saved package")
    if expanded > shutil.disk_usage(target).free:
        raise ValueError("the storage node needs more free space for this package")
    count = 0; next_update = 0
    with tarfile.open(archive, "r|*") as source:
        for member in source:
            if stopped(): raise InterruptedError("package import stopped")
            path = safe_relative(member.name)
            if not member.isfile() or not (path == member_root or member_root in path.parents): continue
            relative = path.relative_to(member_root)
            destination = target / relative
            destination.parent.mkdir(parents=True, exist_ok=True)
            with source.extractfile(member) as reader, destination.open("xb") as writer:
                while block := reader.read(8 * 1024 * 1024):
                    if stopped(): raise InterruptedError("package import stopped")
                    writer.write(block)
            count += 1
            if time.monotonic() >= next_update:
                emit("metrics", phase="restoring-package", prepared_files=count, total_files=len(selected))
                next_update = time.monotonic() + 1
    after = archive.stat()
    if (before.st_size, before.st_mtime_ns, before.st_ctime_ns, before.st_ino) != (after.st_size, after.st_mtime_ns, after.st_ctime_ns, after.st_ino):
        raise ValueError("the package changed during import")
    metadata = {"format": parameters["artifact_format"], "provenance": {
        "source_job_id": parameters.get("source_job_id", ""), "archive_sha256": parameters["archive_sha256"],
        "member_root": member_root.as_posix()}}
    if parameters.get("family"): metadata["family"] = parameters["family"]
    if parameters["artifact_kind"] == "dataset":
        metadata.update(native_dataset(target, parameters))
    emit("events", phase="hashing-restored-files", message="Checking the restored file version before publication.")
    return artifact(parameters["artifact_kind"], target, **metadata)


def native_dataset(root, parameters):
    from input_verification import verify_files
    manifest = root / "dataset-version.json"
    if checksum(manifest) != parameters["dataset_manifest_sha256"]:
        raise ValueError("the dataset version checksum does not match")
    version = json.loads(manifest.read_text())
    formats = {"naim-speech-dataset-v1": ["audio_path", "text", "language"], "naim-text-dataset-v1": ["text"]}
    if version.get("format") not in formats or version["format"] != parameters["artifact_format"] or not version.get("quality", {}).get("valid"):
        raise ValueError("select a complete supported dataset package")
    if version.get("sources"):
        raise ValueError("this package needs linked dataset sources; import each source first")
    files = version["files"]
    actual = {p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file()}
    if actual != {entry["path"] for entry in files} | {"dataset-version.json"}:
        raise ValueError("the dataset package file list differs from its version")
    verify_files(root, files, parameters["dataset_manifest_sha256"])
    columns = formats[version["format"]]; splits = {}; words = Counter()
    needs_words = "audio_path" in columns and not (root / "words.json").exists()
    if needs_words:
        from speech_text import normalize
    for split, summary in version["quality"]["splits"].items():
        name = safe_relative(split + ".jsonl")
        if len(name.parts) != 1: raise ValueError("invalid dataset split name")
        count = 0
        with (root / name).open(encoding="utf-8") as reader:
            for line in reader:
                if stopped(): raise InterruptedError("package import stopped")
                if not line.strip(): continue
                row = json.loads(line)
                if any(not isinstance(row.get(key), str) or not row[key] for key in columns):
                    raise ValueError("dataset records are missing required fields")
                if "audio_path" in columns and not (root / safe_relative(row["audio_path"])).is_file():
                    raise ValueError("a dataset recording is missing from the package")
                if split == "train" and needs_words:
                    words.update(normalize(row["text"]).split())
                count += 1
        if count != summary["rows"]:
            raise ValueError("dataset split size differs from its version")
        splits[split] = count
    if words:
        atomic_json(root / "words.json", ["<unk>"] + [word for word, _ in words.most_common() if word != "<unk>"])
    return {"columns": columns, "splits": splits, "native_manifest_sha256": parameters["dataset_manifest_sha256"]}

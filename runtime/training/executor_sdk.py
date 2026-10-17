"""File protocol for registered Training executors. No training policy lives here."""
import hashlib
import json
import os
from pathlib import Path

from progress import atomic_json


_stop_requested = False


def _request_stop(signum, frame):
    global _stop_requested
    _stop_requested = True


def request():
    # Framework callbacks poll stopped() and save their native checkpoint.
    import signal
    signal.signal(signal.SIGTERM, _request_stop)
    return json.loads(Path(os.environ["NAIM_EXECUTOR_REQUEST"]).read_text(encoding="utf-8"))


def emit(kind, **values):
    if kind not in {"metrics", "logs", "events"}:
        raise ValueError("unsupported progress stream")
    root = Path(os.environ["NAIM_EXECUTOR_OUTPUT"])
    event = {"job_id": os.environ["NAIM_TRAINING_JOB_ID"],
             "attempt": int(os.environ["NAIM_EXECUTOR_ASSIGNMENT"]),
             "ts": __import__("time").time(), **values}
    with (root / (kind + ".jsonl")).open("a", encoding="utf-8") as handle:
        handle.write(json.dumps(event, ensure_ascii=False, allow_nan=False) + "\n")


def stopped():
    if _stop_requested:
        return True
    root = Path(os.environ["NAIM_EXECUTOR_OUTPUT"])
    control = root / "control.json"
    if not control.exists():
        return False
    value = json.loads(control.read_text(encoding="utf-8"))
    return value.get("action") == "stop" and value.get("assignment_id") == int(os.environ["NAIM_EXECUTOR_ASSIGNMENT"])


def checksum(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as handle:
        for block in iter(lambda: handle.read(8 * 1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def artifact(kind, path, **metadata):
    root = Path(path).resolve(strict=True)
    files = [root] if root.is_file() else sorted(p for p in root.rglob("*") if p.is_file())
    if not files:
        raise ValueError("an artifact must contain files")
    entries = []
    for file in files:
        if file.is_symlink() or (root.is_dir() and not file.resolve().is_relative_to(root)):
            raise ValueError("artifact files must stay inside their root")
        before = file.stat()
        digest = checksum(file)
        after = file.stat()
        if (before.st_size, before.st_mtime_ns, before.st_ctime_ns, before.st_ino) != (after.st_size, after.st_mtime_ns, after.st_ctime_ns, after.st_ino):
            raise ValueError("artifact changed during verification")
        entries.append({"path": file.name if root.is_file() else file.relative_to(root).as_posix(),
                        "size_bytes": before.st_size, "sha256": digest})
    identity = hashlib.sha256(json.dumps(entries, sort_keys=True, separators=(",", ":")).encode()).hexdigest()
    return {**metadata, "kind": kind, "path": str(root), "files": entries, "sha256": identity}


def artifact_manifest(value):
    if "files" in value:
        return value
    path = Path(value["manifest_path"])
    if checksum(path) != value["manifest_sha256"]:
        raise ValueError("artifact manifest checksum changed")
    document = json.loads(path.read_text(encoding="utf-8"))
    if document.get("sha256") != value["sha256"] or not isinstance(document.get("files"), list):
        raise ValueError("artifact manifest identity does not match its resource")
    for key in ["kind", "format", "columns", "splits"]:
        if document.get(key) != value.get(key):
            raise ValueError("artifact descriptor differs from its checked manifest: " + key)
    return {**value, "files": document["files"]}


def result(outputs, **metadata):
    atomic_json(Path(os.environ["NAIM_EXECUTOR_RESULT"]), {"schema_version": 1, "outputs": outputs, **metadata})

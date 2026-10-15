"""Check immutable file versions before GPU allocation and detect later changes."""
import hashlib
import json
from pathlib import Path

from progress import atomic_json


def verify_files(root, files, version, progress=None):
    root = Path(root).resolve()
    checked = []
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
    state = {"version": version, "files": checked}
    receipt = root / ".naim-verified-files.json"
    if receipt.is_file() and json.loads(receipt.read_text()) == state:
        return
    for entry in checked:
        if progress:
            if progress.should_stop():
                raise InterruptedError("input verification stopped")
            progress.emit("events", phase="verifying-inputs", file=entry["path"])
        digest = hashlib.sha256()
        with (root / entry["path"]).open("rb") as handle:
            while True:
                block = handle.read(8 * 1024 ** 2)
                if not block:
                    break
                if progress and progress.should_stop():
                    raise InterruptedError("input verification stopped")
                digest.update(block)
        if digest.hexdigest() != entry["sha256"]:
            raise ValueError("input checksum mismatch: " + entry["path"])
        stat = (root / entry["path"]).stat()
        if (stat.st_size, stat.st_mtime_ns, stat.st_ctime_ns, stat.st_ino) != (entry["size"], entry["mtime"], entry["ctime"], entry["inode"]):
            raise ValueError("input changed during verification")
    atomic_json(receipt, state)


def prepare_inputs(job, progress):
    from speech_dataset import materialize
    materialize(job, progress)
    config = job["training_config"]
    caches = config.get("feature_cache_paths") or ([config["feature_cache_path"]] if config.get("feature_cache_path") else [])
    for value in caches:
        root = Path(value)
        manifest = root / "feature-cache.json"
        report = json.loads(manifest.read_text())
        verify_files(root, report["files"], hashlib.sha256(manifest.read_bytes()).hexdigest(), progress)
    source = config["workflow_dataset"]
    report = {**source, "verified_node": job["node_name"], "input_preparation": True}
    progress.report("stopped" if progress.stop_reason else "completed", **report)

"""Build a small, versioned subset from an existing verified dataset."""
import json
import shutil
from pathlib import Path

from progress import atomic_json


def prepare(job, progress):
    from speech_dataset import digest, publish_archive, write_rows
    config, root = job["training_config"], Path(job["output_root"])
    recipe = config["dataset_recipe"]
    source = recipe["sources"][0]
    source_root = Path(source["dataset_root"]).resolve()
    reference = source["dataset_artifact"]
    marker = source_root / "dataset-version.json"
    if digest(marker, progress=progress) != reference["manifest_sha256"]:
        raise ValueError("source dataset manifest checksum mismatch")
    original = json.loads(marker.read_text())
    if not original["quality"]["valid"] or original["version"] != reference["version"]:
        raise ValueError("select a valid source dataset version")
    if original.get("sources"):
        raise ValueError("sample individual sources before mixing them")
    limit = int(recipe["max_rows_per_split"])
    if limit < 1:
        raise ValueError("subset size must be positive")
    known = {entry["path"]: entry for entry in original["files"]}
    copied = set()
    def retain(relative):
        path = (source_root / relative).resolve()
        if not path.is_relative_to(source_root) or relative not in known:
            raise ValueError("subset file is outside the source version")
        if digest(path, progress=progress) != known[relative]["sha256"]:
            raise ValueError("subset source file checksum mismatch")
        destination = root / relative
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(path, destination)
        copied.add(relative)
    splits = {}
    for split in ["train", "validation", "test"]:
        manifest = split + ".jsonl"
        if manifest not in known or digest(source_root / manifest, progress=progress) != known[manifest]["sha256"]:
            raise ValueError("source split checksum mismatch")
        rows = []
        with (source_root / manifest).open(encoding="utf-8") as handle:
            for line in handle:
                if progress.should_stop():
                    raise InterruptedError("dataset sampling stopped")
                row = json.loads(line)
                if row.get("audio_path"):
                    relative = Path(row["audio_path"])
                    if relative.is_absolute():
                        relative = relative.resolve().relative_to(source_root)
                    row["audio_path"] = str(relative)
                    retain(str(relative))
                rows.append(row)
                if len(rows) >= limit:
                    break
        if not rows:
            raise ValueError("source split is empty")
        splits[split] = rows
        write_rows(root / manifest, rows)
        progress.emit("metrics", processed_rows=len(rows), split=split)
    for relative in known:
        if relative == "words.json" or relative == "tokens.model" or relative.startswith("licenses/"):
            retain(relative)
    quality = {"valid": True, "splits": {key: {"rows": len(rows)} for key, rows in splits.items()},
               "dataset_format": original["quality"].get("dataset_format", "speech_jsonl"),
               "source_version": reference["version"], "max_rows_per_split": limit}
    if (root / "words.json").exists():
        quality["word_count"] = len(json.loads((root / "words.json").read_text()))
    atomic_json(root / "quality.json", quality)
    atomic_json(root / "sources.json", {"dataset_artifact": reference, "max_rows_per_split": limit,
                                        "selection": "first records in each official split"})
    files = [{"path": str(path.relative_to(root)), "size_bytes": path.stat().st_size, "sha256": digest(path, progress=progress)}
             for path in sorted(root.rglob("*")) if path.is_file() and (str(path.relative_to(root)) in copied or path.name in {"train.jsonl", "validation.jsonl", "test.jsonl", "quality.json", "sources.json"})]
    atomic_json(root / "dataset-version.json", {"format": original["format"], "storage_node_name": job["node_name"],
                "version": recipe["version"], "files": files, "quality": quality})
    publish_archive(job, progress)

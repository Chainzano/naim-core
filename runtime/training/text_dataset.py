"""Prepare versioned text or conversation data on a storage node."""
import hashlib
import json
from pathlib import Path

from progress import atomic_json


def prepare(job, progress):
    from datasets import load_dataset
    from huggingface_hub import HfApi
    from speech_dataset import digest, publish_archive, write_rows
    config, root = job["training_config"], Path(job["output_root"])
    recipe = config["dataset_recipe"]
    revision = HfApi().dataset_info(recipe["repo_id"], revision=recipe["revision"]).sha
    splits = {}
    for destination, source in recipe["splits"].items():
        progress.emit("events", phase="downloading", split=destination, revision=revision)
        dataset = load_dataset(recipe["repo_id"], recipe.get("configuration") or None,
                               revision=revision, split=source, cache_dir=str(root / "download-cache"))
        rows = []
        for index, record in enumerate(dataset):
            if progress.should_stop():
                raise InterruptedError("text preparation stopped")
            if recipe["dataset_format"] == "chat_messages":
                messages = record[recipe["text_column"]]
                if not isinstance(messages, list) or not messages or any(not isinstance(m, dict) or not isinstance(m.get("content"), str) or not isinstance(m.get("role"), str) for m in messages):
                    raise ValueError("conversation column must contain role/content messages")
                row = {"messages": messages}
            else:
                text = record[recipe["text_column"]]
                if not isinstance(text, str) or not text.strip():
                    raise ValueError("text column contains an empty or non-text value")
                row = {"text": text}
            row["source_id"] = str(index)
            rows.append(row)
            if index % 1000 == 0:
                progress.emit("metrics", processed_rows=index + 1, split=destination)
        if not rows:
            raise ValueError("source split is empty: " + source)
        splits[destination] = rows
    def identity(row):
        value = " ".join(row["text"].split()) if "text" in row else [{**message, "content": " ".join(message["content"].split())} for message in row["messages"]]
        return hashlib.sha256(json.dumps(value, sort_keys=True, ensure_ascii=False).encode()).hexdigest()
    held = {identity(row) for split, rows in splits.items() if split != "train" for row in rows}
    before = len(splits["train"])
    splits["train"] = [row for row in splits["train"] if identity(row) not in held]
    if not splits["train"]:
        raise ValueError("no training rows remain after held-out overlap removal")
    for split, rows in splits.items():
        write_rows(root / (split + ".jsonl"), rows)
    quality = {"valid": True, "dataset_format": recipe["dataset_format"],
               "splits": {key: {"rows": len(rows)} for key, rows in splits.items()},
               "training_duplicates_removed": before - len(splits["train"])}
    atomic_json(root / "quality.json", quality)
    atomic_json(root / "sources.json", {"repository": recipe["repo_id"], "revision": revision,
                                       "splits": recipe["splits"], "text_column": recipe["text_column"]})
    files = [{"path": path.name, "size_bytes": path.stat().st_size, "sha256": digest(path, progress=progress)}
             for path in sorted(root.glob("*.json*")) if path.name in {"train.jsonl", "validation.jsonl", "test.jsonl", "quality.json", "sources.json"}]
    atomic_json(root / "dataset-version.json", {"format": "naim-text-dataset-v1", "storage_node_name": job["node_name"],
                "version": recipe["version"], "files": files, "quality": quality})
    publish_archive(job, progress)

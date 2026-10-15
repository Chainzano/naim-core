"""Inspect explicit dataset files on the selected node without GPU allocation."""
import json
from collections import Counter
from pathlib import Path

from progress import Progress


def inspect_job(job, progress=None):
    progress = progress or Progress(job)
    source = Path(job["dataset_source"])
    config = job.get("training_config", {})
    if job.get("dataset_format") == "speech_jsonl":
        from audio_ctc import load_manifest
        rows = load_manifest(source, config.get("dataset_root"), config.get("dataset_sources"))
        summary = {"format": "speech_jsonl", "rows": len(rows), "valid": True,
                   "audio_seconds": sum(row["duration_seconds"] for row in rows),
                   "languages": dict(Counter(row.get("language", "unknown") for row in rows)),
                   "sample_rates": dict(Counter(row["sample_rate"] for row in rows)),
                   "max_duration_seconds": max(row["duration_seconds"] for row in rows),
                   "min_duration_seconds": min(row["duration_seconds"] for row in rows)}
    else:
        rows = [json.loads(line) for line in source.read_text(encoding="utf-8").splitlines() if line.strip()]
        if not rows:
            raise ValueError("dataset is empty")
        from runner import format_chat_messages
        texts = [format_chat_messages(row[config.get("messages_field", "messages")])
                 if job.get("dataset_format") == "chat_messages" else row[config.get("dataset_text_field", "text")]
                 for row in rows]
        if any(not isinstance(text, str) or not text.strip() for text in texts):
            raise ValueError("dataset has empty or invalid text rows")
        summary = {"format": job.get("dataset_format", "json"), "rows": len(rows), "valid": True,
                   "duplicate_text_rows": len(texts) - len(set(texts))}
    progress.report("completed", artifact_type="inspection", inspection=summary,
                    node_resources=job.get("node_resources", {}))

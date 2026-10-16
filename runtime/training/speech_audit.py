"""Inspect training labels with a CUDA Whisper teacher; never replace labels."""
import hashlib
from collections import defaultdict
from pathlib import Path

import jiwer

from progress import atomic_json
from speech_text import normalize


def choose_rows(rows, seed=42, count=100):
    groups = defaultdict(list)
    for row in rows:
        name = row.get("dataset_source_name", row.get("source"))
        groups[(name, row["duration_seconds"] < 8)].append(row)
    result = []
    for name in sorted({key[0] for key in groups}):
        selected = []
        for short in [True, False]:
            group = sorted(groups[(name, short)], key=lambda row: hashlib.sha256((str(seed) + row["audio_path"]).encode()).digest())
            selected += group[:count // 2]
        result.extend(selected)
    return result


def run_job(job, progress):
    import torch
    from transformers import AutoProcessor, WhisperForConditionalGeneration
    from audio_ctc import load_manifest, read_audio
    config = job["training_config"]
    if config.get("split") != "train" or Path(job["dataset_source"]).name != "train.jsonl":
        raise ValueError("teacher audit accepts training recordings only")
    if not torch.cuda.is_available():
        raise ValueError("teacher audit requires CUDA")
    rows = load_manifest(job["dataset_source"], config.get("dataset_root"), config.get("dataset_sources"))
    names = set(config.get("audit_sources", []))
    if not names:
        raise ValueError("select audit source names")
    per_length = config.get("audit_per_length", 50)
    if isinstance(per_length, bool) or not isinstance(per_length, int) or not 1 <= per_length <= 1000:
        raise ValueError("audit_per_length must be an integer from 1 to 1000")
    selected = choose_rows([row for row in rows if row.get("dataset_source_name") in names], config.get("seed", 42), 2 * per_length)
    for name in names:
        for short in (True, False):
            if sum(row.get("dataset_source_name") == name and (row["duration_seconds"] < 8) == short for row in selected) != per_length:
                raise ValueError("not enough audit recordings in source and length group: " + name)
    if {row.get("dataset_source_name") for row in selected} != names:
        raise ValueError("an audit source is missing")
    processor = AutoProcessor.from_pretrained(job["base_model_path"], local_files_only=True)
    model = WhisperForConditionalGeneration.from_pretrained(job["base_model_path"], dtype=torch.bfloat16,
                local_files_only=True).to("cuda").eval()
    records = []
    for index, row in enumerate(selected):
        if progress.should_stop():
            break
        audio = read_audio(row["audio_path"])
        inputs = processor(audio, sampling_rate=16000, return_tensors="pt", return_attention_mask=True, truncation=False, padding="longest")
        with torch.inference_mode():
            generated = model.generate(input_features=inputs.input_features.to("cuda", torch.bfloat16),
                attention_mask=inputs.attention_mask.to("cuda"), language="en", task="transcribe", max_new_tokens=256, return_timestamps=True)
        hypothesis = normalize(processor.batch_decode(generated, skip_special_tokens=True)[0])
        records.append({"source": row.get("dataset_source_name"), "source_id": row["source_id"],
            "audio_path": row["audio_path"], "reference": row["text"], "teacher": hypothesis,
            "disagreement_wer": jiwer.wer(row["text"], hypothesis), "duration_seconds": row["duration_seconds"]})
        if index % 10 == 0:
            progress.emit("metrics", phase="auditing", processed_rows=index + 1, total_rows=len(selected))
    complete = len(records) == len(selected)
    atomic_json(Path(job["output_root"]) / "audit.json", {"complete": complete, "labels_changed": False,
        "teacher": job["base_model_path"], "records": records})
    progress.report("completed" if complete else "stopped", artifact_type="speech_audit", complete=complete,
                    audited_recordings=len(records), labels_changed=False)

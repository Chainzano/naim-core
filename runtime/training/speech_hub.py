"""Prepare a pinned Parquet speech source on a storage node."""
import hashlib
import io
import json
import shutil
import time
import unicodedata
from collections import Counter
from pathlib import Path

import numpy as np
import pyarrow.parquet as pq
import soundfile as sf
from huggingface_hub import HfApi, HfFileSystem, hf_hub_download

from progress import atomic_json
from speech_dataset import digest, publish_archive, read_normalized_audio, write_rows
from speech_text import normalize


def source_filter(recipe):
    """Exclude declared source rows; keep accepted human transcripts unchanged."""
    def folded(value):
        return unicodedata.normalize("NFKC", value).casefold().strip()
    filters = {}
    for key in ["exclude_text_values", "exclude_text_fragments"]:
        items = recipe.get(key, [])
        if not isinstance(items, list) or len(items) > 64 or any(
                not isinstance(item, str) or not item.strip() or len(item) > 512 for item in items):
            raise ValueError("source text filters require at most 64 nonempty strings, each at most 512 characters")
        filters[key] = [folded(item) for item in items]
    def excluded(text):
        value = folded(str(text))
        return value in filters["exclude_text_values"] or any(fragment in value for fragment in filters["exclude_text_fragments"])
    return excluded


def mono_audio(pcm, rate, identity):
    """Keep mono samples at 16 kHz; resample other rates without mixing channels."""
    if rate <= 0 or pcm.ndim != 2 or pcm.shape[1] < 1:
        raise ValueError(f"unsupported audio format for {identity}: {rate} Hz")
    if pcm.shape[1] != 1 and not np.array_equal(pcm, np.broadcast_to(pcm[:, :1], pcm.shape)):
        raise ValueError(f"distinct audio channels need an explicit channel policy for {identity}")
    mono = pcm[:, :1]
    if rate != 16000 and len(mono):
        from math import gcd
        from scipy.signal import resample_poly
        common = gcd(rate, 16000)
        mono = resample_poly(mono, 16000 // common, rate // common, axis=0).astype(np.float32)
    return mono


def prepare_hub(job, progress, *, publish_package=True):
    def check_stop():
        if progress.should_stop():
            raise InterruptedError("speech source preparation stopped")

    check_stop()
    root = Path(job["output_root"])
    recipe = job["training_config"]["dataset_recipe"]
    exclude_text = source_filter(recipe)
    purpose = recipe.get("purpose", "training")
    if purpose not in {"training", "confirmation"}:
        raise ValueError("unknown speech source purpose")
    if purpose == "confirmation" and {part["split"] for part in recipe["partitions"]} != {"test"}:
        raise ValueError("confirmation sources require test partitions only")
    repository = recipe["repo_id"]
    download_cache = str(root.parent / "source-download-cache")
    revision = HfApi().dataset_info(repository, revision=recipe["revision"]).sha
    recipe["revision"] = revision
    columns = recipe["columns"]
    progress.emit("events", phase="source-metadata", source=recipe["name"], repository=repository, revision=revision)
    license_root = root / "licenses"
    license_root.mkdir(exist_ok=True)
    card_revision = recipe.get("source_card_revision") or revision
    card_revision = HfApi().dataset_info(repository, revision=card_revision).sha
    recipe["source_card_revision"] = card_revision
    card = hf_hub_download(repository, "README.md", repo_type="dataset", revision=card_revision, cache_dir=download_cache)
    shutil.copyfile(card, license_root / "source-README.md")
    files = [entry.rfilename for entry in HfApi().dataset_info(repository, revision=revision).siblings
             if entry.rfilename.endswith(".parquet")]
    fs = HfFileSystem()
    partitions = []
    for part in recipe["partitions"]:
        matched = [name for name in files if name.startswith(part["prefix"])]
        if not matched:
            raise ValueError("no Parquet files for " + part["prefix"])
        partitions.extend((part, name) for name in sorted(matched))
    held_speakers, held_ids, held_text = set(), set(), set()
    metadata_columns = list(dict.fromkeys(columns[key] for key in ["id", "speaker", "text"] if columns.get(key)))
    def record_id(row, filename, index):
        return str(row[columns["id"]]) if columns.get("id") else f"{filename}:{index}"

    def speaker_id(row):
        value = row.get(columns.get("speaker"))
        return str(value) if value is not None and str(value).strip() else None
    # Range reads fetch only metadata. Both English configurations share a speaker namespace.
    for part, filename in partitions:
        if part["split"] == "train":
            continue
        check_stop()
        progress.emit("events", phase="source-metadata", source=recipe["name"], file=filename)
        with fs.open(f"datasets/{repository}@{revision}/{filename}", "rb", block_size=1024 ** 2) as stream:
            for index, row in enumerate(pq.read_table(stream, columns=metadata_columns).to_pylist()):
                if speaker_id(row):
                    held_speakers.add(speaker_id(row))
                held_ids.add(record_id(row, filename, index))
                held_text.add(normalize(row[columns["text"]]))
    maximum_hours = float(recipe.get("max_train_hours", 0))
    selected_ids = None
    if maximum_hours:
        if not np.isfinite(maximum_hours) or maximum_hours <= 0:
            raise ValueError("max_train_hours must be finite and positive")
        start_column, end_column = columns.get("duration_start"), columns.get("duration_end")
        if not start_column or not end_column:
            raise ValueError("bounded speech sampling requires duration start and end columns")
        candidates = []
        for part, filename in partitions:
            if part["split"] != "train":
                continue
            check_stop()
            with fs.open(f"datasets/{repository}@{revision}/{filename}", "rb", block_size=1024 ** 2) as stream:
                values = pq.read_table(stream, columns=list(dict.fromkeys(metadata_columns + [start_column, end_column]))).to_pylist()
            for index, row in enumerate(values):
                identity = record_id(row, filename, index); speaker = speaker_id(row)
                text = normalize(row[columns["text"]]); duration = float(row[end_column]) - float(row[start_column])
                if speaker in held_speakers or identity in held_ids or text in held_text or not text or not np.isfinite(duration) or duration <= 0:
                    continue
                candidates.append((filename, identity, duration))
        selected_ids = bounded_training_ids(candidates, maximum_hours, int(recipe.get("sample_seed", 42)))
    splits = {part["split"]: [] for part, _ in partitions}
    rejected, source_files, invalid_audio = Counter(), [], []
    collapsed_channels = 0
    resampled_recordings = 0
    # Read official held-outs first so PCM exclusions are known before training audio is retained.
    held_pcm = set()
    retained_train_seconds = 0
    processed_rows = 0
    last_progress = 0
    for file_index, (part, filename) in enumerate(sorted(partitions, key=lambda item: item[0]["split"] == "train"), 1):
        if progress.should_stop():
            raise InterruptedError("speech source preparation stopped")
        progress.emit("events", phase="downloading", source=recipe["name"], file=filename,
                      source_file_index=file_index, source_file_count=len(partitions))
        path = Path(hf_hub_download(repository, filename, repo_type="dataset", revision=revision,
                                  cache_dir=download_cache, tqdm_class=progress.download_progress(
                                      phase="downloading", source=recipe["name"], file=filename,
                                      source_file_index=file_index, source_file_count=len(partitions))))
        source_files.append({"path": filename, "sha256": digest(path), "size_bytes": path.stat().st_size})
        progress.emit("events", phase="preparing", source=recipe["name"], file=filename,
                      source_file_index=file_index, source_file_count=len(partitions))
        file_row_index = 0
        for batch in pq.ParquetFile(path).iter_batches(batch_size=16):
            for row in batch.to_pylist():
                if progress.should_stop():
                    raise InterruptedError("speech source preparation stopped")
                processed_rows += 1
                text, identity = normalize(row[columns["text"]]), record_id(row, filename, file_row_index)
                recording_id = f"{filename}:{file_row_index}"
                file_row_index += 1
                if exclude_text(row[columns["text"]]):
                    rejected["source_text_filter"] += 1
                    continue
                speaker = speaker_id(row)
                reason = None
                if part["split"] == "train":
                    if selected_ids is not None and (filename, identity) not in selected_ids:
                        rejected["outside_training_sample"] += 1
                        continue
                    if speaker in held_speakers:
                        reason = "held_out_speaker"
                    elif identity in held_ids:
                        reason = "held_out_source_id"
                    elif text in held_text:
                        reason = "held_out_text"
                if not text:
                    reason = "empty_text"
                if reason:
                    rejected[reason] += 1
                    continue
                encoded = row[columns["audio"]]
                pcm, rate = read_normalized_audio(io.BytesIO(encoded["bytes"]) if encoded.get("bytes") else encoded["path"])
                source_rate = rate
                source_channels = pcm.shape[1]
                pcm = mono_audio(pcm, rate, identity)
                resampled_recordings += rate != 16000 and bool(len(pcm))
                rate = 16000
                collapsed_channels += source_channels > 1
                if not len(pcm):
                    invalid_audio.append({"source_id": identity, "split": part["split"], "reason": "empty_audio"})
                    if part["split"] == "train":
                        rejected["empty_audio"] += 1
                        continue
                if part["split"] == "train" and maximum_hours:
                    if retained_train_seconds + len(pcm) / rate > maximum_hours * 3600:
                        rejected["training_hour_limit"] += 1
                        continue
                pcm_sha = hashlib.sha256(pcm.tobytes()).hexdigest()
                if part["split"] == "train" and pcm_sha in held_pcm:
                    rejected["held_out_pcm"] += 1
                    continue
                if part["split"] != "train":
                    held_pcm.add(pcm_sha)
                if part["split"] == "train":
                    retained_train_seconds += len(pcm) / rate
                # Source IDs can identify a shared prompt rather than one recording.
                relative = Path("audio") / part["split"] / (hashlib.sha256(recording_id.encode()).hexdigest() + ".wav")
                target = root / relative
                target.parent.mkdir(parents=True, exist_ok=True)
                sf.write(target, pcm, rate, format="WAV", subtype="FLOAT")
                restored, actual_rate = read_normalized_audio(target)
                if actual_rate != rate or not np.array_equal(restored, pcm):
                    raise ValueError("prepared waveform differs from source")
                splits[part["split"]].append({"audio_path": str(relative), "text": text,
                    "source_sample_rate": source_rate,
                    "text_original": row.get(columns.get("original_text"), text), "language": recipe["language"],
                    "source": recipe["name"], "subset": part["subset"], "source_id": identity,
                    "recording_id": recording_id,
                    "speaker_id": recipe["speaker_namespace"] + ":" + speaker if speaker else None,
                    "duration_seconds": len(pcm) / rate, "sample_rate": rate,
                    "source_channels": source_channels,
                    "pcm_sha256": pcm_sha, "source_audio_valid": bool(len(pcm)), "sha256": digest(target)})
            if time.monotonic() - last_progress >= 2:
                progress.emit("metrics", phase="preparing", file=filename, processed_rows=processed_rows,
                              prepared_recordings=sum(map(len, splits.values())), excluded=dict(rejected),
                              source_file_index=file_index, source_file_count=len(partitions))
                last_progress = time.monotonic()
        progress.emit("metrics", phase="preparing", file=filename, processed_rows=processed_rows,
                      prepared_recordings=sum(map(len, splits.values())), excluded=dict(rejected),
                      source_file_index=file_index, source_file_count=len(partitions))
    summary = {}
    for split, rows in splits.items():
        write_rows(root / (split + ".jsonl"), rows)
        summary[split] = {"rows": len(rows), "hours": sum(row["duration_seconds"] for row in rows) / 3600,
                          "speakers": len({row["speaker_id"] for row in rows if row["speaker_id"]})}
    required = {"test"} if purpose == "confirmation" else {"train", "validation"}
    if any(not splits.get(split) for split in required):
        raise ValueError("speech source needs nonempty " + ", ".join(sorted(required)) + " sets")
    quality = {"valid": True, "splits": summary, "training_exclusions": dict(rejected),
               "purpose": purpose,
               "duplicate_channel_recordings": collapsed_channels,
               "resampled_recordings": resampled_recordings,
               "sample_rate_policy": "Preserve mono 16 kHz samples; otherwise use scipy.signal.resample_poly after duplicate-channel checks.",
               "text_filters": {key: recipe.get(key, []) for key in ["exclude_text_values", "exclude_text_fragments"]},
               "speaker_overlap_checked": bool(columns.get("speaker")),
               "recording_id_policy": "pinned_file_row",
               "source_id_policy": "source_column" if columns.get("id") else "pinned_file_row",
               "held_out_speakers": len(held_speakers), "invalid_source_audio": invalid_audio,
               "official_evaluation_sets_preserved": not any(recipe.get(key) for key in ["exclude_text_values", "exclude_text_fragments"])}
    atomic_json(root / "quality.json", quality)
    atomic_json(root / "sources.json", {"dataset": repository, "revision": revision,
                "source_card_revision": card_revision, "license": recipe["license"], "license_url": recipe.get("license_url"), "url": "https://huggingface.co/datasets/" + repository,
                "partitions": recipe["partitions"], "files": source_files,
                "text_filters": quality["text_filters"], "sample_rate_policy": quality["sample_rate_policy"],
                "sampling": {"max_train_hours": maximum_hours, "seed": recipe.get("sample_seed", 42)}})
    files = [{"path": str(path.relative_to(root)), "size_bytes": path.stat().st_size, "sha256": digest(path)}
             for path in sorted(root.rglob("*")) if path.is_file() and path.relative_to(root).parts[0]
             in {"audio", "licenses", "quality.json", "sources.json", *(split + ".jsonl" for split in splits)}]
    atomic_json(root / "dataset-version.json", {"format": "naim-speech-dataset-v1", "storage_node_name": job["node_name"],
                "version": recipe["version"], "files": files, "quality": quality})
    if publish_package:
        publish_archive(job, progress)


def bounded_training_ids(candidates, hours, seed):
    if not np.isfinite(hours) or hours <= 0:
        raise ValueError("training hours must be finite and positive")
    selected, seconds = set(), 0
    ordered = sorted(candidates, key=lambda item: hashlib.sha256((str(seed) + ":" + item[0] + ":" + item[1]).encode()).digest())
    for filename, identity, duration in ordered:
        if not np.isfinite(duration) or duration <= 0:
            raise ValueError("invalid training duration")
        if seconds + duration <= hours * 3600:
            selected.add((filename, identity)); seconds += duration
    return selected

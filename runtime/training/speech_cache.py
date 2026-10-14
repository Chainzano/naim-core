"""GPU feature extraction and indexed safetensors shards for frozen speech readers."""
import json
import os
from pathlib import Path

import torch
from safetensors import safe_open
from safetensors.torch import save_file

from progress import atomic_json, frozen_parameter_hash


def identity(row):
    if row.get("sha256"):
        return row["sha256"]
    from speech_dataset import digest
    return digest(row["audio_path"])


class CachedSpeechDataset(torch.utils.data.Dataset):
    def __init__(self, cache, rows, vocabulary):
        self.root, self.rows, self.vocabulary = Path(cache), rows, vocabulary
        report = json.loads((self.root / "feature-cache.json").read_text())
        self.encoder_sha256 = report["encoder_sha256"]
        self.layer = report["audio_feature_layer"]
        entries = [entry for path in sorted(self.root.glob("index-rank-*.json"))
                   for entry in json.loads(path.read_text())]
        self.entries = {entry["id"]: entry for entry in entries}
        missing = [row for row in rows if identity(row) not in self.entries]
        if missing:
            raise ValueError(f"feature cache is incomplete for {len(missing)} requested recordings")

    def __len__(self):
        return len(self.rows)

    def __getitem__(self, index):
        row = self.rows[index]
        entry = self.entries[identity(row)]
        with safe_open(self.root / entry["shard"], framework="pt", device="cpu") as source:
            hidden = source.get_slice("features")[entry["offset"]:entry["offset"] + entry["frames"]]
        return {"cached_features": hidden, "labels": self.vocabulary.encode(row["text"])}


def cached_collator(rows):
    lengths = [len(row["cached_features"]) for row in rows]
    features = torch.zeros(len(rows), max(lengths), rows[0]["cached_features"].shape[-1], dtype=torch.bfloat16)
    mask = torch.zeros(len(rows), max(lengths), dtype=torch.bool)
    labels = torch.full((len(rows), max(len(row["labels"]) for row in rows)), -100, dtype=torch.long)
    for index, row in enumerate(rows):
        features[index, :lengths[index]] = row["cached_features"]
        mask[index, :lengths[index]] = True
        labels[index, :len(row["labels"])] = torch.tensor(row["labels"])
    return {"cached_features": features, "cached_mask": mask, "labels": labels}


def build(job, progress):
    from transformers import AutoFeatureExtractor
    from audio_ctc import audio_features, build_vocabulary, load_encoder, load_manifest, read_audio
    from speech_frontend import GpuAudioFrontend
    if not torch.cuda.is_available():
        raise ValueError("speech feature extraction requires CUDA; CPU fallback is disabled")
    config = job["training_config"]
    rank, world = int(os.environ.get("RANK", 0)), int(os.environ.get("WORLD_SIZE", 1))
    device = torch.device("cuda", int(os.environ.get("LOCAL_RANK", 0)))
    torch.cuda.set_device(device)
    if world > 1:
        torch.distributed.init_process_group("nccl")
    root = Path(job["output_root"])
    rows = load_manifest(job["dataset_source"], config.get("dataset_root"))
    validation = load_manifest(config["validation_source"], config.get("dataset_root"))
    if rank == 0:
        build_vocabulary(job["base_model_path"], rows, root / "vocabulary", config, device)
    if world > 1:
        torch.distributed.barrier()
    encoder = load_encoder(job["base_model_path"]).to(device).eval().requires_grad_(False)
    encoder_sha = frozen_parameter_hash(encoder)
    extractor = AutoFeatureExtractor.from_pretrained(job["base_model_path"])
    frontend = GpuAudioFrontend(extractor, device)
    extractor.save_pretrained(root / "vocabulary") if rank == 0 else None
    pre_projection = config.get("audio_feature_layer") == "last_audio_layer"
    entries, pending, tensors = [], [], []
    shard_index, frame_offset = 0, 0

    def flush():
        nonlocal shard_index, frame_offset
        if not tensors:
            return
        filename = f"features-rank-{rank}-{shard_index:05d}.safetensors"
        save_file({"features": torch.cat(tensors).contiguous()}, str(root / (filename + ".partial")))
        (root / (filename + ".partial")).replace(root / filename)
        entries.extend({**entry, "shard": filename} for entry in pending)
        atomic_json(root / f"index-rank-{rank}.json", entries)
        tensors.clear()
        pending.clear()
        shard_index += 1
        frame_offset = 0

    # Cache all development clips first, so every saved reader can be evaluated.
    assigned = (validation + rows)[rank::world]
    batch_size = int(config.get("feature_batch_size", 16))
    with torch.inference_mode(), torch.autocast("cuda", dtype=torch.bfloat16):
        for offset in range(0, len(assigned), batch_size):
            if progress.should_stop():
                break
            batch = assigned[offset:offset + batch_size]
            pcm = [read_audio(row["audio_path"]) for row in batch]
            with torch.autocast("cuda", enabled=False):
                features = frontend(pcm)
            if offset == 0:
                reference = extractor(pcm, sampling_rate=16000, padding=True, max_length=None,
                                      truncation=False, return_tensors="pt")
                torch.testing.assert_close(features["input_features_mask"].cpu(), reference["input_features_mask"])
                torch.testing.assert_close(features["input_features"].cpu(), reference["input_features"], rtol=1e-4, atol=1e-4)
                progress.emit("events", phase="frontend-verified", message="GPU frontend matches the reference extractor",
                              max_absolute_error=(features["input_features"].cpu() - reference["input_features"]).abs().max().item())
            hidden, mask = audio_features(encoder, features["input_features"],
                                         features["input_features_mask"], pre_projection)
            for index, row in enumerate(batch):
                count = int(mask[index].sum())
                value = hidden[index, :count].to(device="cpu", dtype=torch.bfloat16)
                pending.append({"id": identity(row), "offset": frame_offset, "frames": count,
                                "duration_seconds": row["duration_seconds"]})
                tensors.append(value)
                frame_offset += count
            if len(pending) >= 128:
                flush()
                progress.emit("metrics", step=offset + len(batch), cached_recordings=len(entries),
                              total_recordings=len(assigned), cached_audio_hours=sum(e["duration_seconds"] for e in entries) / 3600)
    flush()
    if world > 1:
        torch.distributed.barrier()
    if rank == 0:
        all_entries = [entry for path in root.glob("index-rank-*.json") for entry in json.loads(path.read_text())]
        report = {"encoder_sha256": encoder_sha, "audio_feature_layer": config.get("audio_feature_layer", "projected"),
                  "recordings": len(all_entries), "expected_recordings": len(rows) + len(validation),
                  "complete": len(all_entries) == len(rows) + len(validation),
                  "cached_audio_hours": sum(e["duration_seconds"] for e in all_entries) / 3600}
        atomic_json(root / "feature-cache.json", report)
        progress.report("stopped" if progress.stop_reason else "completed", artifact_type="speech_features", **report)
    if world > 1:
        torch.distributed.destroy_process_group()

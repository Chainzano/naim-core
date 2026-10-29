"""GPU feature extraction and indexed safetensors shards for frozen speech readers."""
import json
import os
import shutil
from pathlib import Path

import torch
from safetensors import safe_open
from safetensors.torch import save_file

from progress import atomic_json, frozen_parameter_hash
from speech_dataset import digest

_verified_caches = set()


def copy_vocabulary(source, target):
    target = Path(target)
    target.mkdir(parents=True, exist_ok=True)
    for name in ["words.json", "prototypes.safetensors", "tokens.model", "tokens.vocab"]:
        path = Path(source) / name
        if path.is_file(): shutil.copyfile(path, target / name)


def identity(row):
    if row.get("sha256"):
        return row["sha256"]
    from speech_dataset import digest
    return digest(row["audio_path"])


class CachedSpeechDataset(torch.utils.data.Dataset):
    def __init__(self, cache, rows, vocabulary, progress=None, *, source_config_documents=()):
        from acoustic_identity import cache_identity, configuration_proofs
        proofs = configuration_proofs(source_config_documents)
        self.rows, self.vocabulary = rows, vocabulary
        self.entries = {}
        compatibility = None
        for value in (cache if isinstance(cache, list) else [cache]):
            root = Path(value).resolve()
            if progress:
                progress.emit("events", phase="verifying-feature-cache", file=root.name)
            report = json.loads((root / "feature-cache.json").read_text())
            signature = cache_identity(root, report, proofs)
            if compatibility is not None and signature != compatibility:
                raise ValueError("feature caches have incompatible encoders or layers")
            compatibility = signature
            cache_key = (str(root), digest(root / "feature-cache.json"))
            if cache_key not in _verified_caches:
                if not report["files"]:
                    raise ValueError("feature cache has no file checksums")
                from input_verification import verify_files
                verify_files(root, report["files"], cache_key[1], progress)
                _verified_caches.add(cache_key)
            for path in sorted(root.glob("index-rank-*.json")):
                for entry in json.loads(path.read_text()):
                    if not (root / entry["shard"]).resolve().is_relative_to(root):
                        raise ValueError("feature shard leaves its cache root")
                    self.entries.setdefault(entry["id"], (root, entry))
        if compatibility is None:
            raise ValueError("no feature caches selected")
        # These shards contain only acoustic features. Labels use the current
        # reader vocabulary in __getitem__; no cached token IDs are reused.
        self.encoder_sha256 = compatibility["encoder_sha256"]
        self.base_config_sha256 = compatibility["base_config_sha256"]
        self.configuration_kind = compatibility["configuration_kind"]
        self.frontend_sha256 = compatibility["frontend_sha256"]
        self.layer = compatibility["audio_feature_layer"]
        missing = [row for row in rows if identity(row) not in self.entries]
        if missing:
            raise ValueError(f"feature cache is incomplete for {len(missing)} requested recordings")

    def __len__(self):
        return len(self.rows)

    def __getitem__(self, index):
        row = self.rows[index]
        root, entry = self.entries[identity(row)]
        with safe_open(root / entry["shard"], framework="pt", device="cpu") as source:
            hidden = source.get_slice("features")[entry["offset"]:entry["offset"] + entry["frames"]]
        from speech_diagnostics import sample_id
        return {"cached_features": hidden, "labels": self.vocabulary.encode(row["text"]), "sample_id": sample_id(row)}


def filter_training_alignment(dataset, progress=None):
    """Retain training records that can align with their frozen feature frames."""
    retained, excluded = [], []
    for row in dataset.rows:
        key = identity(row)
        _, entry = dataset.entries[key]
        labels = dataset.vocabulary.encode(row["text"])
        required = len(labels) + sum(left == right for left, right in zip(labels, labels[1:]))
        if required > entry["frames"]:
            excluded.append({"id": key, "source": row.get("dataset_source_name", "unknown"),
                             "language": row.get("language"), "frames": entry["frames"],
                             "minimum_frames": required, "reason": "ctc_alignment"})
        else:
            retained.append(row)
    report = {"alignment_checked": True, "input_rows": len(dataset.rows),
              "retained_rows": len(retained), "excluded_rows": len(excluded),
              "excluded_records": excluded}
    if progress:
        progress.emit("events", phase="training-data-checked", input_rows=report["input_rows"],
                      retained_rows=len(retained), excluded_rows=len(excluded),
                      message=f"Training input check: {len(retained)} usable recordings; {len(excluded)} excluded.")
    if not retained:
        raise ValueError("no training recordings can align with the selected CTC vocabulary and feature frames")
    dataset.rows = retained
    return report


def cached_collator(rows):
    lengths = [len(row["cached_features"]) for row in rows]
    features = torch.zeros(len(rows), max(lengths), rows[0]["cached_features"].shape[-1], dtype=torch.bfloat16)
    mask = torch.zeros(len(rows), max(lengths), dtype=torch.bool)
    labels = torch.full((len(rows), max(len(row["labels"]) for row in rows)), -100, dtype=torch.long)
    for index, row in enumerate(rows):
        features[index, :lengths[index]] = row["cached_features"]
        mask[index, :lengths[index]] = True
        labels[index, :len(row["labels"])] = torch.tensor(row["labels"])
    return {"cached_features": features, "cached_mask": mask, "labels": labels,
            "augmentation_ids": torch.tensor([row["sample_id"] for row in rows], dtype=torch.long)}


def load_feature_partitions(job):
    from audio_ctc import load_manifest
    config = job["training_config"]
    sources = set(config.get("feature_sources", []))
    validation_only = config.get("feature_split") == "validation"
    rows = ([] if validation_only else load_manifest(
        job["dataset_source"], config.get("dataset_root"), config.get("dataset_sources"), source_names=sources))
    validation = load_manifest(config["validation_source"], config.get("dataset_root"),
                               config.get("dataset_sources"), source_names=sources, allow_empty=bool(rows))
    if sources and {row.get("dataset_source_name") for row in (validation if validation_only else rows)} != sources:
        raise ValueError("feature source selection is incomplete")
    return rows, validation


def build(job, progress):
    from acoustic_identity import configuration_path, encoder_configuration
    from transformers import AutoFeatureExtractor
    from audio_ctc import audio_features, build_vocabulary, encoder_source_config_sha256, load_encoder, read_audio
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
    selected_sources = set(config.get("feature_sources", []))
    rows, validation = load_feature_partitions(job)
    vocabulary_file = "words.json" if config.get("decoder") == "word_embeddings" else "tokens.model"
    vocabulary_ready = (root / "vocabulary" / vocabulary_file).exists()
    if config.get("decoder") == "word_embeddings":
        vocabulary_ready = vocabulary_ready and (root / "vocabulary" / "prototypes.safetensors").exists()
    if rank == 0 and not vocabulary_ready and config.get("vocabulary_root"):
        copy_vocabulary(config["vocabulary_root"], root / "vocabulary")
        vocabulary_ready = (root / "vocabulary" / vocabulary_file).exists() and (
            config.get("decoder") != "word_embeddings" or (root / "vocabulary" / "prototypes.safetensors").exists())
        if not vocabulary_ready:
            raise ValueError("selected vocabulary is incomplete")
    if rank == 0 and not vocabulary_ready:
        build_vocabulary(job["base_model_path"], rows, root / "vocabulary", config, device, progress)
    if world > 1:
        torch.distributed.barrier()
    encoder = load_encoder(job["base_model_path"]).to(device).eval().requires_grad_(False)
    encoder_sha = frozen_parameter_hash(encoder)
    extractor = AutoFeatureExtractor.from_pretrained(job["base_model_path"])
    frontend = GpuAudioFrontend(extractor, device)
    extractor.save_pretrained(root / "vocabulary") if rank == 0 else None
    pre_projection = config.get("audio_feature_layer") == "last_audio_layer"
    metadata = {"encoder_sha256": encoder_sha, "audio_feature_layer": config.get("audio_feature_layer", "projected"),
                "base_config_sha256": encoder_source_config_sha256(job["base_model_path"]),
                "encoder_config_sha256": encoder_configuration(configuration_path(job["base_model_path"]).read_text()),
                "world_size": world, "feature_sources": sorted(selected_sources), "training_manifest_sha256": digest(job["dataset_source"]),
                "validation_manifest_sha256": digest(config["validation_source"]),
                "vocabulary_sha256": digest(root / "vocabulary" / vocabulary_file),
                "runtime_image": os.environ.get("NAIM_TRAINING_RUNTIME_IMAGE", config.get("training_image", "unrecorded"))}
    if (root / "cache-source.json").exists() and json.loads((root / "cache-source.json").read_text()) != metadata:
        raise ValueError("existing feature cache belongs to another model, dataset or rank layout")
    if rank == 0:
        atomic_json(root / "cache-source.json", metadata)
    index_path = root / f"index-rank-{rank}.json"
    entries = json.loads(index_path.read_text()) if index_path.exists() else []
    existing = {entry["id"] for entry in entries}
    if any(not (root / entry["shard"]).is_file() for entry in entries):
        raise ValueError("an indexed feature shard is missing")
    pending, tensors = [], []
    shard_index, frame_offset = len({entry["shard"] for entry in entries}), 0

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
    assigned = [row for row in (validation + rows)[rank::world] if identity(row) not in existing]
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
            if not torch.isfinite(hidden).all():
                raise ValueError("audio encoder produced non-finite features")
            for index, row in enumerate(batch):
                count = int(mask[index].sum())
                if not count:
                    raise ValueError("audio recording has no usable feature frames")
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
        from speech_dataset import write_rows
        all_entries = [entry for path in root.glob("index-rank-*.json") for entry in json.loads(path.read_text())]
        available = {entry["id"] for entry in all_entries}
        cached_rows = [row for row in rows if identity(row) in available]
        if any(identity(row) not in available for row in validation):
            raise ValueError("the time budget expired before the development features were ready")
        write_rows(root / "cached-train.jsonl", cached_rows)
        write_rows(root / "cached-validation.jsonl", validation)
        retained = [*root.glob("features-*.safetensors"), *root.glob("index-rank-*.json"),
                    root / "cache-source.json", root / "cached-train.jsonl", root / "cached-validation.jsonl",
                    *(path for path in (root / "vocabulary").rglob("*") if path.is_file())]
        report = {**metadata,
                  "recordings": len(all_entries), "expected_recordings": len(rows) + len(validation),
                  "complete": len(all_entries) == len(rows) + len(validation),
                  "cached_audio_hours": sum(e["duration_seconds"] for e in all_entries) / 3600,
                  "training_audio_hours": sum(row["duration_seconds"] for row in cached_rows) / 3600,
                  "files": [{"path": str(path.relative_to(root)), "sha256": digest(path)} for path in sorted(retained)]}
        atomic_json(root / "feature-cache.json", report)
        progress.report("stopped" if progress.stop_reason else "completed", artifact_type="speech_features", **report)
    if world > 1:
        torch.distributed.destroy_process_group()

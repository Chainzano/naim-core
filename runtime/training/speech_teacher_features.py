"""Checked training-only acoustic teacher shards and their dataset view."""
import hashlib
import json
import os
from pathlib import Path
import time

import torch
from safetensors import safe_open
from safetensors.torch import save_file

from speech_dataset import digest, identity

FORMAT = "speech-teacher-features-v1"


def metadata_budget(rows):
    # Two index copies during atomic replacement, shard headers and the final
    # checked-file manifest fit here. Each serialized index entry is bounded.
    return 1024 ** 2 + rows * 32 * 1024


def cache_capacity(value, rows):
    try:
        reserved = int(os.environ.get("NAIM_EXECUTOR_WORKSPACE_BYTES", "0"))
    except ValueError as error:
        raise ValueError("acoustic teacher extraction needs an allocated workspace size") from error
    if reserved <= 0:
        raise ValueError("acoustic teacher extraction needs an allocated workspace size")
    views = Path(value["output_root"]) / "record-views"
    existing = sum(path.stat().st_size for path in views.iterdir() if path.is_file()) if views.exists() else 0
    # Keep framework progress, request and publication files outside the cache.
    limit = reserved - existing - 1024 ** 3
    if limit <= metadata_budget(rows):
        raise ValueError("increase Peak workspace space to hold the teacher cache and its index")
    return limit


def selected_rows(rows, languages):
    from speech_feature_transfer import options
    _, _, requested = options({"teacher_feature_weight": 1, "teacher_feature_languages": languages})
    selected = [row for row in rows if row["language"] in requested]
    if requested - {row["language"] for row in selected}:
        raise ValueError("a requested acoustic teacher language has no training records")
    ids = [identity(row) for row in selected]
    if not selected or len(ids) != len(set(ids)):
        raise ValueError("acoustic teacher records require distinct checked training audio")
    return selected


def extract(rows, encode, target, metadata, *, max_output_bytes, progress=None, read_audio=None, shard_bytes=32 * 1024 * 1024):
    """Publish complete indexed shards; a stopped extraction has no complete marker."""
    from progress import atomic_json
    from executor_sdk import artifact
    if read_audio is None:
        from audio_ctc import read_audio
    import numpy as np
    if not rows or isinstance(shard_bytes, bool) or not isinstance(shard_bytes, int) or shard_bytes < 1:
        raise ValueError("acoustic teacher extraction needs recordings and a positive shard size")
    if (isinstance(max_output_bytes, bool) or not isinstance(max_output_bytes, int)
            or max_output_bytes <= metadata_budget(len(rows))):
        raise ValueError("increase Peak workspace space to hold the teacher cache and its index")
    payload_limit = max_output_bytes - metadata_budget(len(rows))
    target = Path(target)
    target.mkdir()
    index, pending, frames, size, width, total = [], [], 0, 0, None, 0
    shard_index, payload_bytes, last_progress = 0, 0, time.monotonic()

    def flush():
        nonlocal pending, frames, size, shard_index
        if not pending:
            return
        name = f"features-{shard_index:05d}.safetensors"
        save_file({"features": torch.cat(pending)}, target / (name + ".partial"))
        (target / (name + ".partial")).replace(target / name)
        atomic_json(target / "index.json", index)
        pending, frames, size = [], 0, 0
        shard_index += 1

    for row in rows:
        if progress and progress.should_stop():
            raise InterruptedError("acoustic teacher extraction stopped before full coverage")
        audio = read_audio(row["audio_path"])
        if not len(audio) or not np.isfinite(audio).all():
            raise ValueError("acoustic teacher training audio is empty or invalid")
        features = encode(audio).detach().to(device="cpu", dtype=torch.float16).contiguous()
        if features.ndim != 2 or features.shape[0] < 1 or features.shape[1] < 2 or not torch.isfinite(features).all():
            raise ValueError("acoustic teacher returned invalid frame representations")
        if width is not None and features.shape[1] != width:
            raise ValueError("acoustic teacher representation width changed")
        width = features.shape[1]
        amount = features.numel() * features.element_size()
        if payload_bytes + amount > payload_limit:
            raise ValueError("teacher cache capacity reached; increase Peak workspace space before retrying")
        if size and size + amount > shard_bytes:
            flush()
        shard = f"features-{shard_index:05d}.safetensors"
        index.append({"id": identity(row), "shard": shard, "offset": frames, "frames": len(features),
                      "language": row["language"], "source_pcm_sha256": row.get("pcm_sha256"),
                      "decoded_pcm_sha256": hashlib.sha256(audio.tobytes()).hexdigest(), "audio_seconds": len(audio) / 16000})
        if len(json.dumps(index[-1], ensure_ascii=False).encode("utf-8")) > 4096:
            raise ValueError("the acoustic teacher index entry exceeds its reserved size")
        pending.append(features)
        frames += len(features)
        total += len(features)
        size += amount
        payload_bytes += amount
        now = time.monotonic()
        if progress and (now - last_progress >= 2 or len(index) == len(rows)):
            progress.emit("metrics", phase="extracting-teacher-features", rows_done=len(index), total_rows=len(rows))
            last_progress = now
    flush()
    files = artifact("cache", target)["files"]
    report = {**metadata, "format": FORMAT, "split": "train", "complete": True,
              "rows": len(index), "frames": total, "width": width, "dtype": "float16", "files": files,
              "max_output_bytes": max_output_bytes, "payload_bytes": payload_bytes}
    atomic_json(target / "teacher-features.json", report)
    return report


class TeacherFeaturesDataset:
    def __init__(self, dataset, rows, path, dataset_id, languages, *, training_rows=None, progress=None):
        self.dataset, self.rows = dataset, rows
        self.root = Path(path).resolve()
        meta_path = self.root / "teacher-features.json"
        meta = json.loads(meta_path.read_text())
        if meta.get("format") != FORMAT or meta.get("complete") is not True or meta.get("split") != "train" or meta.get("dataset_id") != dataset_id:
            raise ValueError("connect complete acoustic teacher features for this exact training dataset")
        expected_rows = selected_rows(training_rows if training_rows is not None else rows, meta["languages"])
        if meta.get("dtype") != "float16" or isinstance(meta.get("width"), bool) or not isinstance(meta.get("width"), int) or meta["width"] < 2:
            raise ValueError("acoustic teacher cache dimensions or storage dtype are invalid")
        if set(languages) - set(meta["languages"]):
            raise ValueError("acoustic teacher features do not cover the selected languages")
        from input_verification import verify_files
        verify_files(self.root, meta["files"], digest(meta_path), progress)
        verified_paths = {entry["path"] for entry in meta["files"]}
        if "index.json" not in verified_paths:
            raise ValueError("acoustic teacher cache does not bind its index")
        expected = {identity(row): row for row in expected_rows}
        if any(identity(row) not in expected or expected[identity(row)]["language"] != row["language"]
               for row in rows if row["language"] in languages):
            raise ValueError("requested training rows are outside the checked acoustic teacher coverage")
        self.entries = {}
        from artifact_transfer import safe_relative
        for entry in json.loads((self.root / "index.json").read_text()):
            key = entry["id"]
            if key not in expected or key in self.entries or entry["language"] != expected[key]["language"] or entry.get("source_pcm_sha256") != expected[key].get("pcm_sha256"):
                raise ValueError("acoustic teacher features do not match the training audio identities")
            path = (self.root / safe_relative(entry["shard"])).resolve()
            if not path.is_relative_to(self.root) or entry["shard"] not in verified_paths:
                raise ValueError("acoustic teacher shard leaves its cache")
            if any(isinstance(entry[k], bool) or not isinstance(entry[k], int) for k in ["offset", "frames"]) or entry["offset"] < 0 or entry["frames"] < 1:
                raise ValueError("acoustic teacher frame offsets are invalid")
            self.entries[key] = entry
        if set(self.entries) != set(expected) or len(self.entries) != meta["rows"] or len(dataset) != len(rows):
            raise ValueError("acoustic teacher features have incomplete training coverage")
        if sum(entry["frames"] for entry in self.entries.values()) != meta["frames"]:
            raise ValueError("acoustic teacher total frame coverage differs from its index")
        self.languages, self.width = set(languages), meta["width"]
        self.summary = {key: meta[key] for key in ["dataset_id", "teacher_model_id", "languages", "rows", "frames", "width"]}

    def __len__(self):
        return len(self.dataset)

    def __getitem__(self, index):
        row = self.rows[index]
        value = self.dataset[index]
        if row["language"] not in self.languages:
            return value
        entry = self.entries[identity(row)]
        with safe_open(self.root / entry["shard"], framework="pt", device="cpu") as source:
            feature = source.get_slice("features")
            if feature.get_shape()[1:] != [self.width] or entry["offset"] + entry["frames"] > feature.get_shape()[0]:
                raise ValueError("acoustic teacher shard dimensions or frame coverage changed")
            hidden = feature[entry["offset"]:entry["offset"] + entry["frames"]]
        return {**value, "teacher_features": hidden}


def main():
    from audio_ctc import load_manifest
    from executor_sdk import artifact, request, result
    from executors.framework_support import checked_input, cuda, FrameworkProgress
    from executors.speech import native_job
    from speech_teacher import load_gigaam
    value = request()
    data, source = [checked_input(value, name) for name in ["dataset", "model"]]
    job = native_job({**value, "parameters": {**value["parameters"], "split": "train"}}, data, source, selected_splits=["train"])
    rows = load_manifest(job["dataset_source"], job["training_config"]["dataset_root"], job["training_config"]["dataset_sources"],
                         languages=value["parameters"]["languages"], allow_empty=True)
    rows = selected_rows(rows, value["parameters"]["languages"])
    capacity = cache_capacity(value, len(rows))
    device = cuda(value)
    model = load_gigaam(source, value["parameters"], device).requires_grad_(False).eval()
    def encode(audio):
        wave = torch.as_tensor(audio, device=device)[None]
        with torch.inference_mode():
            features, lengths = model(wave, torch.tensor([len(audio)], device=device))
        if features.ndim != 3 or features.shape[0] != 1 or not 1 <= int(lengths[0]) <= features.shape[-1]:
            raise ValueError("the GigaAM encoder did not return valid frame lengths")
        return features[0, :, :int(lengths[0])].T
    target = Path(value["output_root"]) / "teacher-features"
    meta = extract(rows, encode, target, {"dataset_id": data["sha256"], "teacher_model_id": source["sha256"],
                   "teacher_model_name": str(model.cfg.model_name), "languages": value["parameters"]["languages"],
                   "runtime_image": value["resources"]["image"]}, max_output_bytes=capacity, progress=FrameworkProgress(value))
    result({"features": artifact("cache", target, format=FORMAT, dataset_id=data["sha256"]),
            "report": {"kind": "report", "complete": True, "acceptance_eligible": False,
                       "split": "train", "evaluation": {key: meta[key] for key in ["rows", "frames", "width", "languages"]}}})


if __name__ == "__main__":
    main()

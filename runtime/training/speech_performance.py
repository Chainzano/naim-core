"""Paired end-to-end PCM timing on one device, without feature-cache inputs."""
import gc
import hashlib
import os
import time
from pathlib import Path


def sample_rows(rows, maximum):
    groups = {}
    for row in rows:
        if row["duration_seconds"] > 0:
            groups.setdefault(row["language"], []).append(row)
    if not groups or maximum < len(groups):
        raise ValueError("performance sample must cover each language")
    selected = []
    for language, group in sorted(groups.items()):
        selected.extend(sorted(group, key=lambda row: hashlib.sha256(
            str(row.get("pcm_sha256") or row.get("sha256") or row["audio_path"]).encode()).hexdigest())[:maximum // len(groups)])
    return selected


def summarize_pairs(pairs):
    import numpy as np
    if not pairs or any(set(pair) != {"baseline", "candidate"} for pair in pairs):
        raise ValueError("performance comparison requires complete pairs")
    ratios = {"rtf_ratio": [], "latency_p95_ratio": []}
    for pair in pairs:
        before, after = pair["baseline"], pair["candidate"]
        if len(before) != len(after) or not before:
            raise ValueError("performance pair has different coverage")
        for rows in [before, after]:
            if any(not np.isfinite(value) or value <= 0 for value in rows):
                raise ValueError("performance timings must be positive finite seconds")
        ratios["rtf_ratio"].append(sum(after) / sum(before))
        ratios["latency_p95_ratio"].append(float(np.percentile(after, 95) / np.percentile(before, 95)))
    return {key: float(np.median(values)) for key, values in ratios.items()}


def main():
    import torch
    from asr_server import SpeechEngine
    from audio_ctc import load_manifest, read_audio
    from executor_sdk import request, result, stopped, emit
    from executors.framework_support import checked_input, cuda
    from executors.speech import native_job
    value = request()
    data = checked_input(value, "dataset")
    models = {key: checked_input(value, key) for key in ["baseline", "model"]}
    job = native_job(value, data, models["model"])
    rows = load_manifest(job["dataset_source"], job["training_config"]["dataset_root"],
                         job["training_config"].get("dataset_sources"), allow_empty_audio=True)
    rows = sample_rows(rows, value["parameters"]["sample_count"])
    recordings = [(read_audio(row["audio_path"]), row["language"]) for row in rows]
    cuda(value)
    pairs = []
    load_seconds = []
    for repetition in range(value["parameters"]["repeats"]):
        pair = {}
        order = ["baseline", "model"] if repetition % 2 == 0 else ["model", "baseline"]
        for key in order:
            if stopped():
                raise InterruptedError("paired speech timing stopped")
            started = time.perf_counter()
            engine = SpeechEngine(models[key]["path"], "cuda")
            engine.transcribe(*recordings[0])
            torch.cuda.synchronize()
            load_seconds.append({"model": key, "repetition": repetition + 1, "seconds": time.perf_counter() - started})
            timings = []
            for audio, language in recordings:
                if stopped():
                    raise InterruptedError("paired speech timing stopped")
                torch.cuda.synchronize()
                started = time.perf_counter()
                engine.transcribe(audio, language)
                torch.cuda.synchronize()
                timings.append(time.perf_counter() - started)
            pair["candidate" if key == "model" else "baseline"] = timings
            del engine
            gc.collect()
            torch.cuda.empty_cache()
        pairs.append(pair)
        emit("metrics", phase="paired-speech-timing", completed_pairs=len(pairs), total_pairs=value["parameters"]["repeats"])
    metrics = summarize_pairs(pairs)
    from executor_sdk import checksum
    from progress import atomic_json
    from collections import Counter
    report = {"kind": "report", "complete": True, "passed": True, "load_verified": True,
        "evidence_version": 2, "node_name": os.environ.get("NAIM_EXECUTOR_NODE", ""),
        "gpu_ids": value["resources"]["gpu_ids"],
        "candidate_id": models["model"]["sha256"], "baseline_id": models["baseline"]["sha256"],
        "acceptance_eligible": not any(model.get("profile_only", False) for model in models.values()),
        "dataset_manifest_sha256": data["sha256"], "split": value["parameters"]["split"],
        "evaluation": {**metrics, "pairs": len(pairs), "sample_count": len(rows),
                       "languages": dict(Counter(row["language"] for row in rows)),
                       "sample_identity": hashlib.sha256(str([(row.get("pcm_sha256") or checksum(row["audio_path"]), row["language"]) for row in rows]).encode()).hexdigest(),
                       "timing_scope": "warmed batch-1 PCM to final text; frontend, encoder and decoder; no feature cache",
                       "load_and_warmup": load_seconds},
        "hardware": {"gpu_name": torch.cuda.get_device_name(), "torch_version": str(torch.__version__),
                     "cuda_version": torch.version.cuda, "gpu_ids": value["resources"]["gpu_ids"]}}
    atomic_json(Path(value["output_root"]) / "paired-timing.json", {**report, "raw_pairs": pairs})
    result({"report": report})


if __name__ == "__main__":
    main()

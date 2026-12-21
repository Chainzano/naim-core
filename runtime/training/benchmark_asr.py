"""Measure ASR packages or a Voice Listener endpoint on a held-out manifest."""
import argparse
import hashlib
import json
import time
import urllib.request
from collections import defaultdict
from pathlib import Path

import jiwer
import numpy as np

from audio_ctc import load_manifest, normalize, read_audio
from progress import atomic_json


def measure(rows, transcribe, progress=None):
    records = []
    last_progress = time.monotonic()
    audio_seconds = 0.0
    for row in rows:
        if progress and progress.should_stop():
            break
        audio = read_audio(row["audio_path"])
        started = time.perf_counter()
        result = transcribe(audio, row["language"] if row["language"] in {"en", "ru"} else "auto") if len(audio) else {"text": ""}
        records.append({"audio_path": row["audio_path"], "language": row["language"],
                        "pcm_sha256": hashlib.sha256(audio.tobytes()).hexdigest(), "speaker_id": row.get("speaker_id"),
                        "reference": row["text"], "hypothesis": normalize(result.get("text", result.get("transcript", ""))),
                        "subset": row.get("subset", "unspecified"), "source_audio_valid": bool(len(audio)),
                        "audio_seconds": len(audio) / 16000, "elapsed_seconds": time.perf_counter() - started})
        audio_seconds += records[-1]["audio_seconds"]
        now = time.monotonic()
        if progress and (now - last_progress >= 2 or len(records) == len(rows)):
            progress.emit("metrics", phase="evaluating", rows_done=len(records),
                          total_rows=len(rows), audio_seconds=audio_seconds)
            last_progress = now
    groups = defaultdict(list)
    for row in records:
        groups[row["language"]].append(row)
    summaries = {}
    for language, group in groups.items():
        refs, hyps = [r["reference"] for r in group], [r["hypothesis"] for r in group]
        elapsed, duration = sum(r["elapsed_seconds"] for r in group), sum(r["audio_seconds"] for r in group)
        summaries[language] = {"clips": len(group), "wer": jiwer.wer(refs, hyps), "cer": jiwer.cer(refs, hyps),
                               "audio_seconds": duration, "elapsed_seconds": elapsed,
                               "real_time_factor": elapsed / duration if duration else None,
                               "latency_p50_seconds": float(np.median([r["elapsed_seconds"] for r in group])),
                               "latency_p95_seconds": float(np.percentile([r["elapsed_seconds"] for r in group], 95))}
    silent = transcribe(np.zeros(32000, dtype=np.float32), "auto")
    subsets = {}
    for subset in sorted({row["subset"] for row in records}):
        selected = [row for row in records if row["subset"] == subset]
        subsets[subset] = {"clips": len(selected), "wer": jiwer.wer([row["reference"] for row in selected], [row["hypothesis"] for row in selected]),
                           "cer": jiwer.cer([row["reference"] for row in selected], [row["hypothesis"] for row in selected])}
    identities = [{key: row.get(key) for key in ["pcm_sha256", "language", "reference", "subset", "speaker_id"]} for row in records]
    from speech_dataset import digest
    scoring_identity = hashlib.sha256(json.dumps({"rows": identities, "normalizer_sha256": digest(Path(__file__).with_name("speech_text.py"))}, sort_keys=True).encode()).hexdigest()
    from speech_quality import error_summary
    return {"scoring_identity": scoring_identity, "errors": error_summary(records),
            "invalid_source_audio": sum(not row["source_audio_valid"] for row in records),
            "empty_audio_scoring": "empty hypothesis, reference retained", "languages": summaries, "subsets": subsets, "complete": len(records) == len(rows),
            "silence_text": silent.get("text", silent.get("transcript", "")), "records": records}


def run_job(job, progress):
    import os
    import platform
    import resource
    import torch
    from asr_server import SpeechEngine
    rows = load_manifest(job["dataset_source"], job["training_config"].get("dataset_root"),
                         job["training_config"].get("dataset_sources"), allow_empty_audio=True)
    loading_started = time.perf_counter()
    engine = SpeechEngine(job["base_model_path"], "cuda")
    warmup = next(row for row in rows if row["duration_seconds"] > 0)
    engine.transcribe(read_audio(warmup["audio_path"]), warmup["language"])
    torch.cuda.synchronize()
    load_seconds = time.perf_counter() - loading_started
    torch.cuda.reset_peak_memory_stats()
    result = measure(rows, engine.transcribe, progress)
    from speech_quality import error_summary
    result["rows"] = len(result["records"])
    if result["records"]:
        result["wer"] = jiwer.wer([r["reference"] for r in result["records"]],
                                  [r["hypothesis"] for r in result["records"]])
    from executors.quality_evidence import speech_coverage
    source = Path(job["dataset_source"])
    coverage = speech_coverage(source.parent, source.stem, result["rows"])
    result["errors"] = error_summary(result["records"], set(engine.vocabulary.words) if hasattr(engine.vocabulary, "words") else None)
    result["word_vocabulary"] = int(hasattr(engine.vocabulary, "words"))
    if job["training_config"].get("selection_subsets") and result["complete"]:
        from speech_diagnostics import hard_wer
        result["hard_wer"] = hard_wer({name + "_wer": value["wer"] for name, value in result["subsets"].items()}, job["training_config"]["selection_subsets"])
    result["peak_allocated_mib"] = torch.cuda.max_memory_allocated() / 2 ** 20
    result["peak_reserved_mib"] = torch.cuda.max_memory_reserved() / 2 ** 20
    properties = torch.cuda.get_device_properties(torch.cuda.current_device())
    hardware = {"gpu_name": properties.name, "gpu_total_memory_bytes": properties.total_memory,
                "architecture": platform.machine(), "torch_version": str(torch.__version__),
                "cuda_version": torch.version.cuda, "visible_cuda_devices": os.environ.get("CUDA_VISIBLE_DEVICES", ""),
                "logical_cuda_device": torch.cuda.current_device()}
    result["hardware"] = hardware
    result["load_and_warmup_seconds"] = load_seconds
    peak_rss = resource.getrusage(resource.RUSAGE_SELF).ru_maxrss
    result["process_peak_rss_bytes"] = peak_rss if platform.system() == "Darwin" else peak_rss * 1024
    atomic_json(Path(job["output_root"]) / "evaluation.json", result)
    progress.emit("metrics", step=1, **{f"eval_{key}_wer": value["wer"] for key, value in result["subsets"].items()})
    from model_artifact import model_precision, model_quantization
    progress.report("stopped" if progress.stop_reason else "completed", artifact_type="speech_evaluation",
                    coverage=coverage, evidence_version=2, passed=result["complete"],
                    gpu_ids=job["training_config"].get("gpu_ids", []),
                    quantization=model_quantization(engine.model.encoder),
                    precision=model_precision(engine.model), hardware=hardware,
                    process_peak_rss_bytes=result["process_peak_rss_bytes"],
                    load_and_warmup_seconds=load_seconds, load_verified=result["complete"],
                    model_size_bytes=sum(path.stat().st_size for path in Path(job["base_model_path"]).rglob("*") if path.is_file()),
                    evaluation={key: value for key, value in result.items() if key != "records"})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", required=True)
    parser.add_argument("--dataset-root")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--package")
    source.add_argument("--endpoint")
    parser.add_argument("--device", default="cuda")
    parser.add_argument("--output", required=True)
    args = parser.parse_args()
    rows = load_manifest(args.manifest, args.dataset_root, allow_empty_audio=True)
    started = time.perf_counter()
    warmup = next(row for row in rows if row["duration_seconds"] > 0)
    if args.package:
        import torch
        from asr_server import SpeechEngine
        engine = SpeechEngine(args.package, args.device)
        # Warm the encoder with actual speech; silence bypasses model execution.
        engine.transcribe(read_audio(warmup["audio_path"]), warmup["language"])
        if engine.device.type == "cuda":
            torch.cuda.reset_peak_memory_stats(engine.device)
        transcribe = engine.transcribe
    else:
        def transcribe(audio, language):
            body = (np.clip(audio, -1, 1) * 32767).astype("<i2").tobytes()
            request = urllib.request.Request(args.endpoint.rstrip("/") + "/v1/transcribe/pcm?sample_rate=16000&channels=1&language=" + language,
                data=body, headers={"Content-Type": "audio/pcm", "X-Maglev-Pcm-Encoding": "s16le"})
            with urllib.request.urlopen(request, timeout=120) as response:
                return json.load(response)
        transcribe(read_audio(warmup["audio_path"]), warmup["language"])
    load_seconds = time.perf_counter() - started
    result = measure(rows, transcribe)
    result.update(source=args.package or args.endpoint, device=args.device if args.package else "remote",
                  warmup_seconds=load_seconds)
    if args.package and engine.device.type == "cuda":
        result["peak_allocated_mib"] = torch.cuda.max_memory_allocated(engine.device) / 2**20
        result["peak_reserved_mib"] = torch.cuda.max_memory_reserved(engine.device) / 2**20
    atomic_json(Path(args.output), result)
    print(json.dumps({k: v for k, v in result.items() if k != "records"}, ensure_ascii=False), flush=True)


if __name__ == "__main__":
    main()

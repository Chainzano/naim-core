"""Measure ASR packages or a Voice Listener endpoint on a held-out manifest."""
import argparse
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
    for row in rows:
        if progress and progress.should_stop():
            break
        audio = read_audio(row["audio_path"])
        started = time.perf_counter()
        result = transcribe(audio, row["language"] if row["language"] in {"en", "ru"} else "auto")
        records.append({"audio_path": row["audio_path"], "language": row["language"],
                        "reference": row["text"], "hypothesis": normalize(result.get("text", result.get("transcript", ""))),
                        "subset": row.get("subset", "unspecified"),
                        "audio_seconds": len(audio) / 16000, "elapsed_seconds": time.perf_counter() - started})
    groups = defaultdict(list)
    for row in records:
        groups[row["language"]].append(row)
    summaries = {}
    for language, group in groups.items():
        refs, hyps = [r["reference"] for r in group], [r["hypothesis"] for r in group]
        elapsed, duration = sum(r["elapsed_seconds"] for r in group), sum(r["audio_seconds"] for r in group)
        summaries[language] = {"clips": len(group), "wer": jiwer.wer(refs, hyps), "cer": jiwer.cer(refs, hyps),
                               "audio_seconds": duration, "elapsed_seconds": elapsed,
                               "real_time_factor": elapsed / duration,
                               "latency_p50_seconds": float(np.median([r["elapsed_seconds"] for r in group])),
                               "latency_p95_seconds": float(np.percentile([r["elapsed_seconds"] for r in group], 95))}
    silent = transcribe(np.zeros(32000, dtype=np.float32), "auto")
    subsets = {}
    for subset in sorted({row["subset"] for row in records}):
        selected = [row for row in records if row["subset"] == subset]
        subsets[subset] = {"clips": len(selected), "wer": jiwer.wer([row["reference"] for row in selected], [row["hypothesis"] for row in selected]),
                           "cer": jiwer.cer([row["reference"] for row in selected], [row["hypothesis"] for row in selected])}
    return {"languages": summaries, "subsets": subsets, "complete": len(records) == len(rows),
            "silence_text": silent.get("text", silent.get("transcript", "")), "records": records}


def run_job(job, progress):
    import torch
    from asr_server import SpeechEngine
    rows = load_manifest(job["dataset_source"], job["training_config"].get("dataset_root"))
    engine = SpeechEngine(job["base_model_path"], "cuda")
    engine.transcribe(read_audio(rows[0]["audio_path"]), rows[0]["language"])
    torch.cuda.reset_peak_memory_stats()
    result = measure(rows, engine.transcribe, progress)
    result["peak_allocated_mib"] = torch.cuda.max_memory_allocated() / 2 ** 20
    result["peak_reserved_mib"] = torch.cuda.max_memory_reserved() / 2 ** 20
    atomic_json(Path(job["output_root"]) / "evaluation.json", result)
    progress.emit("metrics", step=1, **{f"eval_{key}_wer": value["wer"] for key, value in result["subsets"].items()})
    progress.report("stopped" if progress.stop_reason else "completed", artifact_type="speech_evaluation",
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
    rows = load_manifest(args.manifest, args.dataset_root)
    started = time.perf_counter()
    if args.package:
        import torch
        from asr_server import SpeechEngine
        engine = SpeechEngine(args.package, args.device)
        # Warm the encoder with actual speech; silence bypasses model execution.
        engine.transcribe(read_audio(rows[0]["audio_path"]), rows[0]["language"])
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
        transcribe(read_audio(rows[0]["audio_path"]), rows[0]["language"])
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

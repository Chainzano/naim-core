"""Calibrate CTC blank decisions on development data with one acoustic pass."""
import hashlib
import json
import math
import shutil
from pathlib import Path

import jiwer

from progress import atomic_json
from speech_diagnostics import hard_wer, validate_options
from speech_text import normalize


def summarize(records, subsets):
    output = {}
    for name in sorted({row["subset"] for row in records}):
        group = [row for row in records if row["subset"] == name]
        measured = jiwer.process_words([row["reference"] for row in group], [row["hypothesis"] for row in group])
        output[name] = {"clips": len(group), "wer": measured.wer, "substitutions": measured.substitutions,
                        "deletions": measured.deletions, "insertions": measured.insertions}
    values = {key + "_wer": value["wer"] for key, value in output.items()}
    return {"subsets": output, "hard_wer": hard_wer(values, subsets)}


def eligible(evaluation, config):
    for name, maximum in config.get("retention_limits", {}).items():
        if name not in evaluation["subsets"] or evaluation["subsets"][name]["wer"] > maximum:
            return False
    baseline = config.get("baseline_evaluation")
    if baseline:
        for name in config.get("retention_subsets", []):
            if (name not in evaluation["subsets"] or name not in baseline["subsets"]
                    or evaluation["subsets"][name]["wer"] > baseline["subsets"][name]["wer"]):
                return False
    return True


def select_calibration(candidates):
    valid = [row for row in candidates if row["eligible"]]
    # Always retain a report; a caller must not promote an ineligible result.
    return min(valid or candidates, key=lambda row: (row["evaluation"]["hard_wer"], abs(row["bias"]), row["bias"]))


def run_job(job, progress):
    import torch
    from safetensors.torch import save_file
    from audio_ctc import load_manifest, read_audio
    from asr_server import SpeechEngine
    from speech_dataset import digest
    config = job["training_config"]
    if config.get("split", "validation") != "validation" or Path(job["dataset_source"]).name != "validation.jsonl":
        raise ValueError("blank calibration requires the development split")
    validate_options(config)
    subsets = config.get("selection_subsets", [])
    if not subsets:
        raise ValueError("calibration requires development scoring subsets")
    biases = config.get("blank_bias_candidates", [-2, -1, -.5, 0, .5, 1])
    if (not isinstance(biases, list) or not biases or len(biases) > 21
            or any(isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) or abs(v) > 10 for v in biases)
            or len(set(biases)) != len(biases)):
        raise ValueError("blank bias candidates must be distinct bounded finite numbers")
    if 0 not in biases:
        raise ValueError("calibration must include the original zero-bias decoder")
    for name, maximum in config.get("retention_limits", {}).items():
        if not isinstance(name, str) or isinstance(maximum, bool) or not isinstance(maximum, (int, float)) or not math.isfinite(maximum) or maximum < 0:
            raise ValueError("retention limits require subset names and finite nonnegative WER values")
    rows = load_manifest(job["dataset_source"], config.get("dataset_root"), config.get("dataset_sources"), allow_empty_audio=True)
    engine = SpeechEngine(job["base_model_path"], "cuda")
    root = Path(job["output_root"]); scores_root = root / "scores"; scores_root.mkdir(exist_ok=True)
    records = {value: [] for value in biases}
    for index, row in enumerate(rows):
        if progress.should_stop():
            progress.report("stopped", artifact_type="speech_calibration", complete=False)
            return
        audio = read_audio(row["audio_path"])
        original_output = engine.transcribe(audio, row["language"], capture_scores=True) if len(audio) else {
            "text": "", "_ctc_scores": {"blank": torch.empty(0), "spoken": torch.empty(0), "tokens": torch.empty(0, dtype=torch.long)}}
        scores = original_output["_ctc_scores"]
        name = hashlib.sha256(row["audio_path"].encode()).hexdigest()
        save_file({key: value.contiguous() for key, value in scores.items()}, str(scores_root / (name + ".safetensors")))
        gpu = {key: value.to(engine.device) for key, value in scores.items()}
        for bias in biases:
            ids = torch.where(gpu["blank"] + bias >= gpu["spoken"], 0, gpu["tokens"])
            hypothesis = normalize(engine.vocabulary.decode(ids.cpu().tolist()))
            if bias == 0 and engine.config.get("ctc_blank_logit_bias", 0) == 0 and hypothesis != normalize(original_output["text"]):
                raise ValueError("compact CTC scores do not reproduce the original decoder")
            records[bias].append({"reference": row["text"], "hypothesis": hypothesis,
                                  "subset": row.get("subset", "unspecified"), "score_id": name})
        if index % 100 == 0:
            progress.emit("metrics", phase="calibrating", processed_rows=index + 1, total_rows=len(rows))
    if 0 not in records:
        raise ValueError("calibration must include the original zero-bias decoder")
    original = summarize(records[0], subsets)
    effective = {**config, "baseline_evaluation": config.get("baseline_evaluation") or original}
    candidates = []
    for bias in biases:
        evaluation = summarize(records[bias], subsets)
        candidates.append({"bias": bias, "evaluation": evaluation, "eligible": eligible(evaluation, effective)})
    selected = select_calibration(candidates)
    artifact = root / "asr"
    from speech_checkpoint import copy_model_files
    copy_model_files(Path(job["base_model_path"]), artifact, progress, config.get("link_frozen_encoder", False))
    settings = json.loads((artifact / "asr-config.json").read_text())
    from model_artifact import model_quantization
    settings["encoder_quantization"] = model_quantization(engine.model.encoder)
    settings["ctc_blank_logit_bias"] = selected["bias"]
    atomic_json(artifact / "asr-config.json", settings)
    atomic_json(root / "calibration.json", {"complete": True, "candidates": candidates, "selected": selected,
        "dataset_sha256": digest(Path(job["dataset_source"])), "reader_sha256": digest(Path(job["base_model_path"]) / "reader.safetensors"),
        "encoder_file_sha256": digest(Path(job["base_model_path"]) / "audio_encoder" / "model.safetensors"),
        "normalizer_sha256": digest(Path(__file__).with_name("speech_text.py")), "inference_config": engine.config})
    atomic_json(root / "evaluation.json", {**selected["evaluation"], "records": records[selected["bias"]], "complete": True})
    progress.emit("metrics", step=1, eval_hard_wer=selected["evaluation"]["hard_wer"], ctc_blank_logit_bias=selected["bias"])
    progress.report("completed", artifact_type="asr", artifact_path=str(artifact),
                    model_size_bytes=sum(path.stat().st_size for path in artifact.rglob("*") if path.is_file()),
                    quantization=settings.get("encoder_quantization", ""), evaluation=selected["evaluation"],
                    original_evaluation=original, calibration={"eligible": selected["eligible"], "bias": selected["bias"], "candidates": len(candidates)}, complete=True)

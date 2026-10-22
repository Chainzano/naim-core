"""Calibrate CTC blank decisions on development data with one acoustic pass."""
import hashlib
import json
import math
import shutil
from pathlib import Path

import jiwer

from progress import atomic_json
from speech_diagnostics import blank_bias, hard_wer, validate_options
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


def compare_biases(records, subsets, config):
    """Compare global offsets, then one composition of language-specific offsets."""
    candidates = [{"bias": bias, "evaluation": summarize(rows, subsets)} for bias, rows in records.items()]
    for candidate in candidates:
        candidate["eligible"] = eligible(candidate["evaluation"], config)
    global_choice = select_calibration(candidates)
    if not config.get("calibrate_by_language", True):
        return candidates, records[global_choice["bias"]]
    language_biases = {}
    languages = sorted({row.get("language") for row in records[0]} - {None, "", "auto", "mul"})
    for language in languages:
        names = {row["subset"] for row in records[0] if row.get("language") == language}
        scoring = [name for name in subsets if name in names]
        if not scoring:
            continue
        local_config = {**config,
            "retention_limits": {key: value for key, value in config.get("retention_limits", {}).items() if key in names},
            "retention_subsets": [name for name in config.get("retention_subsets", []) if name in names]}
        choices = []
        for bias, rows in records.items():
            measured = summarize([row for row in rows if row.get("language") == language], scoring)
            choices.append({"bias": bias, "evaluation": measured, "eligible": eligible(measured, local_config)})
        language_biases[language] = select_calibration(choices)["bias"]
    combined = [records[language_biases.get(row.get("language"), global_choice["bias"])][index]
                for index, row in enumerate(records[0])]
    measured = summarize(combined, subsets)
    candidates.append({"bias": global_choice["bias"], "language_biases": language_biases,
                       "evaluation": measured, "eligible": eligible(measured, config)})
    selected = select_calibration(candidates)
    return candidates, combined if "language_biases" in selected else records[selected["bias"]]


def run_job(job, progress):
    import torch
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
    root = Path(job["output_root"])
    artifact = root / "asr"
    from speech_checkpoint import copy_model_files
    copy_model_files(Path(job["base_model_path"]), artifact, progress, config.get("link_frozen_encoder", False))
    engine = SpeechEngine(artifact, "cuda")
    if engine.config.get("ctc_search", "greedy") != "greedy":
        raise ValueError("calibrate blank offsets with greedy decoding before comparing beam search")
    records = {value: [] for value in biases}
    from calibration_records import CalibrationRecords
    from calibration_resume import identity
    with CalibrationRecords(root, identity(job), config.get("calibration_resume_root")) as journal:
        for index, row in enumerate(rows):
            if progress.should_stop():
                progress.report("stopped", artifact_type="speech_calibration", complete=False)
                return
            cached = journal.read(index, row, len(biases))
            if cached is not None:
                for bias, record in zip(biases, cached):
                    records[bias].append(record)
                journal.write(index, cached)
                if index % 100 == 0:
                    progress.emit("metrics", phase="calibration-resuming", processed_rows=index + 1, total_rows=len(rows))
                continue
            audio = read_audio(row["audio_path"])
            original_output = engine.transcribe(audio, row["language"], capture_scores=True) if len(audio) else {
                "text": "", "_ctc_scores": {"blank": torch.empty(0), "spoken": torch.empty(0), "tokens": torch.empty(0, dtype=torch.long)}}
            scores = original_output["_ctc_scores"]
            name = hashlib.sha256(row["audio_path"].encode()).hexdigest()
            gpu = {key: value.to(engine.device) for key, value in scores.items()}
            for bias in biases:
                ids = torch.where(gpu["blank"] + bias >= gpu["spoken"], 0, gpu["tokens"])
                hypothesis = normalize(engine.vocabulary.decode(ids.cpu().tolist()))
                if bias == 0 and blank_bias(engine.config, row["language"]) == 0 and hypothesis != normalize(original_output["text"]):
                    raise ValueError("compact CTC scores do not reproduce the original decoder")
                records[bias].append({"reference": row["text"], "hypothesis": hypothesis,
                                      "subset": row.get("subset", "unspecified"), "language": row["language"], "score_id": name})
            journal.write(index, [records[bias][-1] for bias in biases])
            if index % 100 == 0:
                progress.emit("metrics", phase="calibrating", processed_rows=index + 1, total_rows=len(rows))
    if 0 not in records:
        raise ValueError("calibration must include the original zero-bias decoder")
    original = summarize(records[0], subsets)
    effective = {**config, "baseline_evaluation": config.get("baseline_evaluation") or original}
    candidates, selected_records = compare_biases(records, subsets, effective)
    selected = select_calibration(candidates)
    settings = json.loads((artifact / "asr-config.json").read_text())
    from model_artifact import model_quantization
    settings["encoder_quantization"] = model_quantization(engine.model.encoder)
    settings["ctc_blank_logit_bias"] = selected["bias"]
    settings["ctc_blank_logit_bias_by_language"] = selected.get("language_biases", {})
    atomic_json(artifact / "asr-config.json", settings)
    atomic_json(root / "calibration.json", {"complete": True, "candidates": candidates, "selected": selected,
        "dataset_sha256": digest(Path(job["dataset_source"])), "reader_sha256": digest(Path(job["base_model_path"]) / "reader.safetensors"),
        "encoder_file_sha256": digest(Path(job["base_model_path"]) / "audio_encoder" / "model.safetensors"),
        "normalizer_sha256": digest(Path(__file__).with_name("speech_text.py")), "inference_config": engine.config})
    atomic_json(root / "evaluation.json", {**selected["evaluation"], "records": selected_records, "complete": True})
    progress.emit("metrics", step=1, eval_hard_wer=selected["evaluation"]["hard_wer"], ctc_blank_logit_bias=selected["bias"])
    progress.report("completed", artifact_type="asr", artifact_path=str(artifact),
                    model_size_bytes=sum(path.stat().st_size for path in artifact.rglob("*") if path.is_file()),
                    quantization=settings.get("encoder_quantization", ""), evaluation=selected["evaluation"],
                    original_evaluation=original, calibration={"eligible": selected["eligible"], "bias": selected["bias"],
                        "language_biases": selected.get("language_biases", {}), "candidates": len(candidates)}, complete=True)

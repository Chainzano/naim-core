"""Inspect bounded development alternatives; reference selection is diagnostic only."""
from collections import defaultdict
import hashlib
import json
import math
import os
from pathlib import Path
import re
import time

import jiwer

from speech_decoder import probe_options
from speech_text import normalize


def select_rows(rows, languages):
    if (not isinstance(languages, list)
            or any(not isinstance(code, str) or not re.fullmatch(r"[a-z]{2,3}", code) for code in languages)
            or len(languages) != len(set(languages))):
        raise ValueError("inspection languages must be distinct language codes")
    available = {row["language"] for row in rows}
    if set(languages) - available:
        raise ValueError("an inspection language has no development recordings")
    selected = [row for row in rows if not languages or row["language"] in languages]
    if not selected:
        raise ValueError("decoder inspection requires development recordings")
    return selected


def score_record(reference, production, alternatives):
    if not isinstance(reference, str) or not normalize(reference):
        raise ValueError("decoder inspection requires a nonempty human reference")
    if not isinstance(production, str) or not isinstance(alternatives, list) or not alternatives:
        raise ValueError("decoder inspection returned incomplete hypotheses")
    reference, production = normalize(reference), normalize(production)
    candidates = []
    for item in alternatives:
        if (not isinstance(item, dict) or not isinstance(item.get("text"), str) or isinstance(item.get("score"), bool)
                or not isinstance(item.get("score"), (int, float)) or not math.isfinite(item["score"])):
            raise ValueError("decoder alternatives require text and finite scores")
        candidates.append({"hypothesis": normalize(item["text"]), "score": item["score"]})
    hypotheses = [production, *[item["hypothesis"] for item in candidates]]
    counts = []
    for hypothesis in hypotheses:
        edits = jiwer.process_words(reference, hypothesis)
        counts.append(edits.substitutions + edits.deletions + edits.insertions)
    # The production result is always available. A tie retains it.
    best = min(range(len(hypotheses)), key=lambda index: (counts[index], index))
    return {"reference": reference, "hypothesis": production, "alternatives": candidates,
            "beam_hypothesis": hypotheses[1], "oracle_hypothesis": hypotheses[best], "oracle_index": best,
            "reference_words": len(reference.split()), "production_errors": counts[0],
            "beam_errors": counts[1], "oracle_errors": counts[best],
            "reference_in_beam": any(item["hypothesis"] == reference for item in candidates)}


def summarize(records):
    if not records:
        raise ValueError("decoder inspection has no scored recordings")
    words = sum(row["reference_words"] for row in records)
    return {"recordings": len(records), "reference_words": words,
            **{key + "_wer": sum(row[key + "_errors"] for row in records) / words
               for key in ["production", "beam", "oracle"]},
            "recoverable_word_errors": sum(row["production_errors"] - row["oracle_errors"] for row in records),
            "production_error_recordings": sum(row["production_errors"] > 0 for row in records),
            "recordings_with_better_alternative": sum(row["oracle_errors"] < row["production_errors"] for row in records),
            "reference_in_beam_recordings": sum(row["reference_in_beam"] for row in records),
            "mean_retained_alternatives": sum(len(row["alternatives"]) for row in records) / len(records),
            "multi_chunk_recordings": sum(row["chunks"] > 1 for row in records),
            "invalid_source_audio": sum(not row["source_audio_valid"] for row in records)}


def inspect_rows(rows, transcribe, options, progress=None, audio_reader=None):
    if audio_reader is None:
        from audio_ctc import read_audio
        audio_reader = read_audio
    options = probe_options(options)
    records, last_progress = [], time.monotonic()
    for row in rows:
        if progress and progress.should_stop():
            raise InterruptedError("decoder inspection stopped")
        audio = audio_reader(row["audio_path"])
        if len(audio):
            output = transcribe(audio, row["language"], decoder_probe=options)
        else:
            output = {"text": "", "_decoder_probe": {"options": options, "chunks": 0,
                      "hypotheses": [{"text": "", "score": 0.0}]}}
        probe = output.get("_decoder_probe", {})
        hypotheses = probe.get("hypotheses", [])
        if probe.get("options") != options or not 1 <= len(hypotheses) <= options["n_best"]:
            raise ValueError("decoder inspection did not retain the requested bounded search")
        record = score_record(row["text"], output.get("text"), hypotheses)
        record.update({key: row.get(key) for key in ["audio_path", "language", "subset", "speaker_id"]})
        record.update(pcm_sha256=hashlib.sha256(audio.tobytes()).hexdigest(),
                      audio_seconds=len(audio) / 16000, source_audio_valid=bool(len(audio)), chunks=probe["chunks"])
        records.append(record)
        now = time.monotonic()
        if progress and (now - last_progress >= 2 or len(records) == len(rows)):
            progress.emit("metrics", phase="inspecting-decoder", rows_done=len(records), total_rows=len(rows))
            last_progress = now
    if len(records) != len(rows):
        raise ValueError("decoder inspection has incomplete recording coverage")
    groups = defaultdict(list)
    for row in records:
        groups[row["language"]].append(row)
    return {"overall": summarize(records), "languages": {language: summarize(group) for language, group in groups.items()},
            "records": records}


def main():
    from asr_server import SpeechEngine
    from audio_ctc import load_manifest
    from executor_sdk import artifact, checksum, request, result
    from executors.framework_support import checked_input, cuda, FrameworkProgress
    from executors.speech import native_job
    from progress import atomic_json

    value = request()
    data, model = [checked_input(value, key) for key in ["dataset", "model"]]
    parameters = value["parameters"]
    options = probe_options({key: parameters[key] for key in
                            ["n_best", "ctc_beam_size", "ctc_beam_tokens", "ctc_beam_threshold"] if key in parameters})
    job = native_job({**value, "parameters": {**parameters, "split": "validation"}}, data, model,
                     selected_splits=["validation"])
    rows = load_manifest(job["dataset_source"], job["training_config"]["dataset_root"],
                         job["training_config"].get("dataset_sources"), allow_empty_audio=True)
    rows = select_rows(rows, parameters.get("languages", []))
    cuda(value)
    engine = SpeechEngine(model["path"], "cuda")
    measured = inspect_rows(rows, engine.transcribe, options, FrameworkProgress(value))
    identities = [{key: row.get(key) for key in ["pcm_sha256", "language", "reference", "subset", "speaker_id"]}
                  for row in measured["records"]]
    identity = {"rows": identities, "normalizer_sha256": checksum(Path(__file__).with_name("speech_text.py"))}
    scoring_id = hashlib.sha256(json.dumps(identity, sort_keys=True).encode()).hexdigest()
    report = {"kind": "report", "complete": True, "acceptance_eligible": False,
              "candidate_id": model["sha256"], "dataset_manifest_sha256": data["sha256"], "split": "validation",
              "scoring_identity": scoring_id, "search": options,
              "saved_decoder": {key: engine.config[key] for key in ["ctc_search", "ctc_blank_logit_bias",
                  "ctc_blank_logit_bias_by_language", "ctc_lm_weight", "ctc_lm_language", "ctc_lm_sha256"] if key in engine.config},
              "evaluation": {key: measured[key] for key in ["overall", "languages"]},
              "scope": "Production text and bounded chunk-wise beam alternatives before punctuation; same wake-phrase removal.",
              "limits": ["Reference text selects the reported oracle; it is not an inference method or a quality acceptance result.",
                         "Chunk combinations are pruned by summed decoder scores. Missing reference text does not prove acoustic failure.",
                         "This diagnostic is not a deployment speed check."],
              "hardware": {"node_name": os.environ.get("NAIM_EXECUTOR_NODE", ""), "gpu_ids": value["resources"]["gpu_ids"]}}
    target = Path(value["output_root"]) / "hypotheses"
    target.mkdir()
    atomic_json(target / "inspection.json", {**report, "records": measured["records"]})
    result({"report": report, "hypotheses": artifact("dataset", target, format="speech-decoder-hypotheses-v1", complete=True)})


if __name__ == "__main__":
    main()

"""Development-only error groups from retained predictions; no model inference."""
from collections import Counter, defaultdict
import json
from pathlib import Path


def audit(measured, training_rows=None):
    import jiwer
    if measured.get("complete") is not True or not measured.get("records"):
        raise ValueError("error audit requires complete development predictions")
    frequency = None
    if training_rows is not None:
        from speech_text import normalize
        frequency = Counter((row["language"], word) for row in training_rows for word in normalize(row["text"]).split())
    coverage = defaultdict(Counter)
    groups, edits, speakers, speaker_errors = defaultdict(Counter), defaultdict(Counter), defaultdict(set), defaultdict(Counter)
    seen = set()
    for row in measured["records"]:
        key = row["pcm_sha256"]
        if key in seen:
            raise ValueError("development predictions contain repeated PCM identities")
        seen.add(key)
        alignment = jiwer.process_words(row["reference"], row["hypothesis"])
        counts = {name: getattr(alignment, name) for name in ["substitutions", "deletions", "insertions"]}
        counts.update(clips=1, reference_words=len(row["reference"].split()), empty_hypotheses=int(not row["hypothesis"]),
                      unknown_speaker=int(not row.get("speaker_id")))
        length = "short" if row["audio_seconds"] < 3 else "medium" if row["audio_seconds"] < 10 else "long"
        language = row["language"]
        if row.get("speaker_id"):
            speaker_errors[(language, row["subset"], row["speaker_id"])].update(counts)
        for kind, name in [("language", language), ("subset", row["subset"]), ("duration", length)]:
            group = (language, kind, name)
            groups[group].update(counts)
            if row.get("speaker_id"):
                speakers[group].add((row["subset"], row["speaker_id"]))
        refs, hyps = row["reference"].split(), row["hypothesis"].split()
        for entry in alignment.alignments[0]:
            if entry.type != "equal":
                left = " ".join(refs[entry.ref_start_idx:entry.ref_end_idx])
                right = " ".join(hyps[entry.hyp_start_idx:entry.hyp_end_idx])
                edits[language][(entry.type, left, right)] += 1
            if frequency is not None:
                for word in refs[entry.ref_start_idx:entry.ref_end_idx]:
                    occurrences = frequency[(language, word)]
                    bucket = "0" if occurrences == 0 else "1-4" if occurrences < 5 else "5-19" if occurrences < 20 else "20-99" if occurrences < 100 else "100+"
                    for subset in [None, row["subset"]]:
                        counts = coverage[(language, subset, bucket)]
                        counts["reference_words"] += 1
                        counts["reference_errors"] += entry.type != "equal"
    result = []
    for (language, kind, name), counts in sorted(groups.items()):
        errors = sum(counts[key] for key in ["substitutions", "deletions", "insertions"])
        result.append({"language": language, "group": kind, "name": name, **dict(counts),
                       "known_speakers": len(speakers[(language, kind, name)]),
                       "wer": errors / max(1, counts["reference_words"])})
    by_speaker = [{"language": language, "subset": subset, "speaker_id": speaker, **dict(counts),
        "wer": sum(counts[key] for key in ["substitutions", "deletions", "insertions"]) / max(1, counts["reference_words"])}
        for (language, subset, speaker), counts in sorted(speaker_errors.items()) if counts["clips"] >= 3]
    evaluation = {"rows": len(seen), "scoring_identity": measured["scoring_identity"],
                "groups": result, "vocabulary_errors": measured.get("errors", []),
                "worst_speakers": sorted(by_speaker, key=lambda row: -row["wer"])[:50],
                "speaker_ranking_scope": "Up to 50 speakers with at least 3 recordings; unknown speakers are not grouped together.",
                "common_edits": {language: [{"kind": kind, "reference": left, "hypothesis": right, "count": count}
                    for (kind, left, right), count in counts.most_common(30)] for language, counts in sorted(edits.items())}}
    if frequency is not None:
        evaluation["training_word_frequency"] = [
            {"language": language, "subset": subset, "training_occurrences": bucket, **dict(counts)}
            for (language, subset, bucket), counts in sorted(coverage.items(), key=lambda item: (
                item[0][0], item[0][1] or "", item[0][2]))]
        evaluation["frequency_interpretation"] = "Counts describe training-source text, not sampled exposure. Reference-side errors exclude insertions. These groups do not establish an error cause."
    return {"kind": "report", "complete": True, "passed": True, "split": "validation",
            "acceptance_eligible": False, "evaluation": evaluation}


def main():
    from executor_sdk import request, result
    from executors.framework_support import checked_input
    value = request()
    source = checked_input(value, "predictions", files=["identity.json", "evaluation.json"])
    root = Path(source["path"])
    identity = json.loads((root / "identity.json").read_text())
    if identity.get("split") != "validation":
        raise ValueError("error decisions accept development predictions only")
    training = None
    rows = None
    if "training_dataset" in value["inputs"]:
        from executors.speech_inputs import read_rows
        training = checked_input(value, "training_dataset", files=["train.jsonl"])
        rows = read_rows(training, "train")
        if not rows:
            raise ValueError("connect a nonempty training dataset for word coverage")
    report = {**audit(json.loads((root / "evaluation.json").read_text()), rows), **identity}
    report["input_verification_scope"] = "Used metadata files only. Source audio and model tensors were not read."
    report["acceptance_eligible"] = False
    if training is not None:
        report["training_dataset_id"] = training["sha256"]
    result({"report": report})


if __name__ == "__main__":
    main()

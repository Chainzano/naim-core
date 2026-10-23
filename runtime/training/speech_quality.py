"""Compare complete speech checks on the same recordings and scoring rules."""
import math


def compare(baseline, candidate):
    for report in [baseline, candidate]:
        if report.get("complete") is not True or report.get("passed") is not True:
            raise ValueError("speech comparison needs two complete successful checks")
        if not report.get("candidate_id") or not report.get("dataset_manifest_sha256"):
            raise ValueError("speech comparison needs checked model and dataset identities")
    for key in ["dataset_manifest_sha256", "split"]:
        if baseline.get(key) != candidate.get(key):
            raise ValueError("speech checks use different data or splits")
    before, after = baseline["evaluation"], candidate["evaluation"]
    if before.get("rows") != after.get("rows") or not before.get("rows"):
        raise ValueError("speech checks have different or empty coverage")
    if before.get("scoring_identity") != after.get("scoring_identity") or not before.get("scoring_identity"):
        raise ValueError("speech checks use different recordings or scoring rules")
    if not before["languages"] or set(before["languages"]) != set(after["languages"]):
        raise ValueError("speech checks cover different languages")
    languages = {}
    for language, current in after["languages"].items():
        previous = before["languages"][language]
        if previous["clips"] != current["clips"] or not current["clips"]:
            raise ValueError("speech checks have different language coverage")
        old, new = previous["wer"], current["wer"]
        if any(isinstance(v, bool) or not isinstance(v, (int, float)) or not math.isfinite(v) or v < 0 for v in [old, new]):
            raise ValueError("speech WER must be finite and nonnegative")
        languages[language] = {"baseline_wer": old, "candidate_wer": new, "wer_delta": round(new - old, 12),
                               "relative_wer_reduction": round((old - new) / old, 12) if old else 0,
                               "clips": current["clips"]}
    return {"kind": "report", "complete": True, "passed": True,
            "candidate_id": candidate["candidate_id"], "baseline_id": baseline["candidate_id"],
            "model_source": candidate.get("model_source"),
            "dataset_manifest_sha256": candidate["dataset_manifest_sha256"], "split": candidate["split"],
            "load_verified": candidate.get("load_verified") is True,
            "acceptance_eligible": candidate.get("acceptance_eligible", True) and baseline.get("acceptance_eligible", True),
            "evaluation": {"languages": languages, "rows": after["rows"], "scoring_identity": after["scoring_identity"],
                           "balanced_candidate_wer": sum(row["candidate_wer"] for row in languages.values()) / len(languages),
                           "balanced_baseline_wer": sum(row["baseline_wer"] for row in languages.values()) / len(languages)}}


def error_summary(records, vocabulary=None):
    import jiwer
    from collections import Counter
    groups = {}
    for row in records:
        key = (row["language"], row["subset"])
        group = groups.setdefault(key, Counter())
        measured = jiwer.process_words(row["reference"], row["hypothesis"])
        group.update(clips=1, substitutions=measured.substitutions, deletions=measured.deletions,
                     insertions=measured.insertions, reference_words=len(row["reference"].split()))
        if vocabulary is not None:
            words = row["reference"].split()
            unknown = {index for index, word in enumerate(words) if word not in vocabulary}
            group["oov_words"] += len(unknown)
            # Count reference-side errors once. Insertions have no reference word.
            for alignment in measured.alignments[0]:
                if alignment.type in {"delete", "substitute"}:
                    group["oov_word_errors"] += sum(index in unknown for index in range(alignment.ref_start_idx, alignment.ref_end_idx))
    return [{"language": language, "subset": subset, **dict(values)}
            for (language, subset), values in sorted(groups.items())]


def diagnose(report, parameters):
    if report.get("complete") is not True or report.get("split") != "validation":
        raise ValueError("speech decisions require complete development evidence")
    rows = [row for row in report["evaluation"]["errors"] if row["language"] == parameters["language"]]
    if not rows or any("oov_words" not in row for row in rows):
        raise ValueError("the requested language has no word-vocabulary diagnostics")
    words = sum(row["reference_words"] for row in rows)
    errors = sum(row["substitutions"] + row["deletions"] + row["insertions"] for row in rows)
    word_fraction = sum(row["oov_words"] for row in rows) / max(1, words)
    error_fraction = sum(row["oov_word_errors"] for row in rows) / max(1, errors)
    thresholds = [parameters["oov_word_threshold"], parameters["oov_error_threshold"]]
    if any(isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not 0 < value <= 1 for value in thresholds):
        raise ValueError("OOV thresholds must be positive bounded fractions")
    return {"kind": "report", "complete": True, "passed": True, "candidate_id": report["candidate_id"],
            "split": "validation", "parameters": parameters,
            "evaluation": {"oov_word_fraction": word_fraction, "oov_error_fraction": error_fraction,
                           "oov_trigger_ratio": max(word_fraction / thresholds[0], error_fraction / thresholds[1])}}


def main():
    from executor_sdk import request, result
    value = request()
    if value["operation"] == "diagnose":
        result({"report": diagnose(value["inputs"]["report"], value["parameters"])})
    else:
        result({"report": compare(value["inputs"]["baseline"], value["inputs"]["candidate"])})


if __name__ == "__main__":
    main()

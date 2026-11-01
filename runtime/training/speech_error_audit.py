"""Development-only error groups from retained predictions; no model inference."""
from collections import Counter, defaultdict
import json
from pathlib import Path


def audit(measured):
    import jiwer
    if measured.get("complete") is not True or not measured.get("records"):
        raise ValueError("error audit requires complete development predictions")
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
    result = []
    for (language, kind, name), counts in sorted(groups.items()):
        errors = sum(counts[key] for key in ["substitutions", "deletions", "insertions"])
        result.append({"language": language, "group": kind, "name": name, **dict(counts),
                       "known_speakers": len(speakers[(language, kind, name)]),
                       "wer": errors / max(1, counts["reference_words"])})
    by_speaker = [{"language": language, "subset": subset, "speaker_id": speaker, **dict(counts),
        "wer": sum(counts[key] for key in ["substitutions", "deletions", "insertions"]) / max(1, counts["reference_words"])}
        for (language, subset, speaker), counts in sorted(speaker_errors.items()) if counts["clips"] >= 3]
    return {"kind": "report", "complete": True, "passed": True, "split": "validation",
            "evaluation": {"rows": len(seen), "scoring_identity": measured["scoring_identity"],
                "groups": result, "vocabulary_errors": measured.get("errors", []),
                "worst_speakers": sorted(by_speaker, key=lambda row: -row["wer"])[:50],
                "speaker_ranking_scope": "Up to 50 speakers with at least 3 recordings; unknown speakers are not grouped together.",
                "common_edits": {language: [{"kind": kind, "reference": left, "hypothesis": right, "count": count}
                    for (kind, left, right), count in counts.most_common(30)] for language, counts in sorted(edits.items())}}}


def main():
    from executor_sdk import request, result
    from executors.framework_support import checked_input
    value = request()
    source = checked_input(value, "predictions")
    root = Path(source["path"])
    identity = json.loads((root / "identity.json").read_text())
    if identity.get("split") != "validation":
        raise ValueError("error decisions accept development predictions only")
    result({"report": {**audit(json.loads((root / "evaluation.json").read_text())), **identity}})


if __name__ == "__main__":
    main()

"""Evidence for a complete independent evaluation of a checked dataset."""
import json
from pathlib import Path

from artifact_transfer import safe_relative


def sampled_split(quality, split):
    if "max_rows_per_split" in quality or split in quality.get("sampled_splits", []):
        return True
    key = split if quality.get("split_mode", "preserve") == "preserve" else "train"
    sampling = quality.get("source_sampling", {})
    return sampling.get("source_counts", {}).get(key) != sampling.get("selected_counts", {}).get(key)


def speech_coverage(root, split, evaluated):
    root = Path(root)
    quality_file = root / "quality.json"
    if not quality_file.is_file():
        return {}
    quality = json.loads(quality_file.read_text(encoding="utf-8"))
    splits = quality.get("splits", {})
    if split not in splits or not {"train", "validation"}.issubset(splits):
        return {}
    # Use the recording identity. The same words can occur in different recordings.
    seen = {}
    overlap = 0
    count = 0
    for name in splits:
        path = root / safe_relative(name + ".jsonl")
        if not path.is_file():
            return {}
        with path.open(encoding="utf-8") as stream:
            for line in stream:
                if not line.strip():
                    continue
                row = json.loads(line)
                identity = row.get("pcm_sha256")
                if not identity:
                    return {}
                if seen.setdefault(identity, name) != name:
                    overlap += 1
                if name == split:
                    count += 1
    sampling = quality.get("source_sampling", {})
    key = split if quality.get("split_mode", "preserve") == "preserve" else "train"
    original = sampling.get("source_counts", {})
    return {"source_rows": original.get(split, count) if key == split else count,
            "evaluated_rows": evaluated, "sampled": sampled_split(quality, split),
            "overlap_rows": overlap}


def coverage(dataset, split, metrics):
    if not dataset.get("path"):
        return {}
    root = Path(dataset["path"])
    evaluated = metrics.get("scored_rows", metrics.get("rows"))
    if dataset.get("format") in {"naim-speech-dataset-v1", "naim-speech-mixture-v1"}:
        return speech_coverage(root, split, evaluated)
    if dataset.get("format") == "naim-punctuation-data-v1":
        quality = json.loads((root / "data-quality.json").read_text(encoding="utf-8"))
        # partition_rows removes every development and training overlap before export.
        if quality.get("cross_split_matches") != {}:
            return {}
        return {"source_rows": quality["splits"][split]["rows"], "evaluated_rows": evaluated,
                "sampled": False, "overlap_rows": 0}
    path = root / "dataset.json"
    if not path.is_file():
        return {}
    manifest = json.loads(path.read_text(encoding="utf-8"))
    matches = manifest.get("cross_split_matches")
    if not isinstance(matches, dict):
        return {}
    count = manifest.get("splits", {}).get(split)
    sampling = manifest.get("source_sampling", {})
    original = sampling.get("source_counts", {})
    key = split if manifest["split_mode"] == "preserve" else "train"
    expected = original.get(split, count) if key == split else count
    return {"source_rows": expected, "evaluated_rows": evaluated,
            "sampled": sampled_split(manifest, split), "overlap_rows": sum(matches.values())}


def independent(report):
    evidence = report.get("coverage", {})
    total = evidence.get("source_rows")
    measured = report.get("evaluation", {})
    actual = measured.get("scored_rows", measured.get("rows", measured.get("episodes")))
    return (report.get("evidence_version") == 2 and report.get("split") in {"test", "accented-test"}
            and bool(report.get("dataset_manifest_sha256"))
            and type(total) is int and total > 0 and type(actual) is int
            and total == evidence.get("evaluated_rows") == actual
            and evidence.get("sampled") is False and evidence.get("overlap_rows") == 0)

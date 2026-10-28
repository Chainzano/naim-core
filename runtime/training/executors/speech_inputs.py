"""Compose speech views and bind existing acoustic caches through checked inputs."""
from collections import Counter
import json
import os
from pathlib import Path

from executor_sdk import artifact, checksum, request, result, stopped
from executors.framework_support import checked_input
from progress import atomic_json


def dependency(key, value):
    return {"key": key, **{name: value[name] for name in ["kind", "format", "sha256"]}}


def read_rows(source, split):
    path = Path(source["path"]) / (split + ".jsonl")
    if not path.is_file():
        return []
    rows = []
    with path.open(encoding="utf-8") as stream:
        for line in stream:
            if stopped():
                raise InterruptedError("speech input preparation stopped")
            if line.strip():
                rows.append(json.loads(line))
    return rows


def source_bindings(base):
    if base["format"] == "naim-speech-mixture-v1":
        specs = json.loads((Path(base["path"]) / "sources.json").read_text())["sources"]
        bindings = {source["name"]: base["dependency_bindings"][source.get("dependency_key", source["name"])] for source in specs}
        weights = {source["name"]: source["sampling_weight"] for source in specs}
    else:
        bindings = {"training": base}
        weights = {"training": 1}
    return bindings, weights


def source_descriptors(bindings, weights):
    sources = []
    for name, source in bindings.items():
        marker = checksum(Path(source["path"]) / "dataset-version.json")
        version = json.loads((Path(source["path"]) / "dataset-version.json").read_text())["version"]
        if source.get("native_manifest_sha256", marker) != marker:
            raise ValueError("speech source native marker changed")
        sources.append({"name": name, "dependency_key": name,
                        "dataset_artifact": {"manifest_sha256": marker, "version": version},
                        "sampling_weight": weights.get(name, 1)})
    return sources


def publish_mixture(value, base, bindings, weights, splits, quality, version):
    from speech_dataset import write_rows
    import shutil
    target = Path(value["output_root"]) / "speech"
    target.mkdir()
    sources = source_descriptors(bindings, weights)
    for split, rows in splits.items():
        write_rows(target / (split + ".jsonl"), rows)
    shutil.copyfile(Path(base["path"]) / "words.json", target / "words.json")
    atomic_json(target / "sources.json", {"sources": sources})
    atomic_json(target / "quality.json", quality)
    atomic_json(target / "dataset-version.json", {"format": "naim-speech-mixture-v1", "version": version,
        "storage_node_name": value["node_name"], "quality": quality, "sources": sources, "files": artifact("dataset", target)["files"]})
    output = artifact("dataset", target, format="naim-speech-mixture-v1", splits=quality["splits"],
                      dependencies=[dependency(name, source) for name, source in bindings.items()],
                      native_manifest_sha256=checksum(target / "dataset-version.json"))
    output["dependency_bindings"] = bindings
    return output


def compose(value):
    from speech_mixture import protect_training
    base, checks = [checked_input(value, key) for key in ["training", "checks"]]
    bindings, weights = source_bindings(base)
    check_name = "checks-" + checks["sha256"][:8]
    if check_name in bindings:
        raise ValueError("independent check source conflicts with a training source")
    bindings[check_name] = checks
    def base_rows(split):
        return [{**row, "dataset_source_name": row.get("dataset_source_name", "training")} for row in read_rows(base, split)]
    fresh = {split: [{**row, "dataset_source_name": check_name} for row in read_rows(checks, split)]
             for split in ["validation", "test"]}
    if not all(fresh.values()):
        raise ValueError("independent speech checks require validation and test rows")
    # New official test rows take priority over older development data.
    validation, dev_exclusions = protect_training(base_rows("validation") + fresh["validation"], fresh["test"])
    splits = {"validation": validation, "test": fresh["test"]}
    for split in base.get("splits", {}):
        if split not in {"train", "validation", "test"}:
            splits[split] = base_rows(split)
    if read_rows(base, "test"):
        splits["regression-test"] = base_rows("test")
    splits["train"], exclusions = protect_training(base_rows("train"), [row for group in splits.values() for row in group])
    if not splits["train"] or not validation:
        raise ValueError("speech composition left an empty training or development partition")
    quality = {"valid": True, "splits": {key: len(rows) for key, rows in splits.items()},
               "training_exclusions": exclusions, "development_exclusions": dev_exclusions,
               "vocabulary_policy": "preserve", "final_test_source": checks["sha256"],
               "training_sources": dict(Counter(row["dataset_source_name"] for row in splits["train"]))}
    return publish_mixture(value, base, bindings, weights, splits, quality, "speech-" + checks["sha256"][:16])


def augment(value):
    """Add training-only sources; preserve every existing held-out partition."""
    from speech_mixture import protect_training
    base = checked_input(value, "training")
    additions = checked_input(value, "additions")
    bindings, weights = source_bindings(base)
    supplied = value["parameters"]["sampling_weights"]
    names = [source.get("source_name") for source in additions]
    import math
    if (not names or any(not isinstance(name, str) or not name for name in names)
            or len(set(names)) != len(names) or set(names) != set(supplied)
            or any(isinstance(weight, bool) or not isinstance(weight, (int, float))
                   or not math.isfinite(weight) or weight <= 0 for weight in supplied.values())):
        raise ValueError("connect distinct training sources with matching positive sampling weights")
    splits = {split: [{**row, "dataset_source_name": row.get("dataset_source_name", "training")} for row in read_rows(base, split)]
              for split in dict.fromkeys(["train", "validation", "test", *base.get("splits", {})])}
    for name, source in zip(names, additions):
        if name in bindings:
            raise ValueError("additional training source name conflicts with an existing source")
        if any(read_rows(source, split) for split in dict.fromkeys(["validation", "test", *source.get("splits", {})]) if split != "train"):
            raise ValueError("additional speech data must contain training rows only")
        rows = read_rows(source, "train")
        if not rows:
            raise ValueError("additional speech source has no training rows")
        bindings[name], weights[name] = source, supplied[name]
        splits["train"].extend({**row, "dataset_source_name": name} for row in rows)
    held = [row for split, rows in splits.items() if split != "train" for row in rows]
    if not held:
        raise ValueError("preserve nonempty protected speech checks when adding training data")
    splits["train"], exclusions = protect_training(splits["train"], held)
    seen, unique = set(), []
    duplicates = 0
    for row in splits["train"]:
        key = row.get("pcm_sha256") or row["sha256"]
        if key in seen:
            duplicates += 1
        else:
            unique.append(row)
            seen.add(key)
    if any(not any(row["dataset_source_name"] == name for row in unique) for name in names):
        raise ValueError("an additional source has no distinct protected training rows")
    splits["train"] = unique
    quality = {"valid": True, "splits": {split: len(rows) for split, rows in splits.items()},
               "base_dataset": base["sha256"], "training_exclusions": exclusions, "duplicate_training_pcm": duplicates,
               "held_out_partitions_preserved": True, "vocabulary_policy": "preserve",
               "training_sources": dict(Counter(row["dataset_source_name"] for row in unique))}
    return publish_mixture(value, base, bindings, weights, splits, quality, value["parameters"]["version"])


def bind_features(value):
    from acoustic_identity import cache_identity, configuration_proofs
    data = checked_input(value, "dataset")
    caches = checked_input(value, "caches")
    if not caches:
        raise ValueError("connect at least one acoustic cache")
    documents = value.get("parameters", {}).get("source_config_documents", [])
    proofs = configuration_proofs(documents)
    available, compatibility = set(), None
    for cache in caches:
        root = Path(cache["path"])
        meta = json.loads((root / "feature-cache.json").read_text())
        current = cache_identity(root, meta, proofs)
        if compatibility is not None and current != compatibility:
            differences = ", ".join(key for key in current if current[key] != compatibility[key])
            raise ValueError("acoustic caches use different encoders or audio settings: " + differences +
                             ". For an exported encoder, attach the exact source configuration proofs.")
        compatibility = current
        for path in root.glob("index-rank-*.json"):
            available.update(entry["id"] for entry in json.loads(path.read_text()))
    expected = {row["sha256"] for split in ["train", "validation"] for row in read_rows(data, split)}
    missing = expected - available
    if missing:
        raise ValueError(f"audio caches do not cover {len(missing)} requested recordings")
    target = Path(value["output_root"]) / "features"
    target.mkdir()
    atomic_json(target / "feature-set.json", {"complete": True, "dataset_id": data["sha256"],
                "recordings": len(expected), "compatibility": compatibility,
                "source_config_documents": documents, "cache_ids": [cache["sha256"] for cache in caches]})
    bindings = {"dataset": data, **{"cache-" + str(index): cache for index, cache in enumerate(caches)}}
    output = artifact("cache", target, format="gemma-audio-feature-set-v1", dataset_id=data["sha256"],
                      dependencies=[dependency(key, source) for key, source in bindings.items()])
    output["dependency_bindings"] = bindings
    return output


def main():
    value = request()
    value["node_name"] = os.environ["NAIM_EXECUTOR_NODE"]
    if value["operation"] == "compose":
        result({"dataset": compose(value)})
    elif value["operation"] == "augment":
        result({"dataset": augment(value)})
    elif value["operation"] == "bind_features":
        result({"features": bind_features(value)})
    else:
        raise ValueError("unsupported speech input operation")


if __name__ == "__main__":
    main()

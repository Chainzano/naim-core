"""Compose speech views and bind existing acoustic caches through checked inputs."""
from collections import Counter
import json
import os
from pathlib import Path

from executor_sdk import artifact, checksum, emit, request, result, stopped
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


def confirmation(value):
    """Keep new test records separate from every prior project partition."""
    import hashlib
    import numpy as np
    import soundfile as sf
    from speech_mixture import protect_training
    from speech_text import normalize

    candidates, previous = [checked_input(value, key) for key in ["candidates", "exclude"]]
    if not previous or len({source["sha256"] for source in previous}) != len(previous):
        raise ValueError("Connect each prior speech dataset once.")
    params = value["parameters"]
    minimum, maximum = params["min_recordings_per_language"], params["max_recordings_per_language"]
    per_speaker, seed = params["max_recordings_per_speaker"], params["sample_seed"]
    if any(isinstance(n, bool) or not isinstance(n, int) or n < 1 for n in [minimum, maximum, per_speaker]) or minimum > maximum:
        raise ValueError("Set positive recording limits and keep the minimum at most the maximum.")
    languages = params["languages"]
    if not languages or len(set(languages)) != len(languages):
        raise ValueError("Select each confirmation language once.")
    bindings = {"candidate-" + source["sha256"]: source for source in candidates}
    if not candidates or len(bindings) != len(candidates) or any(source["format"] != "naim-speech-dataset-v1" for source in candidates):
        raise ValueError("Connect each prepared speech dataset once.")
    prior = [row for source in previous
             for split in dict.fromkeys(["train", "validation", "test", *source.get("splits", {})])
             for row in read_rows(source, split)]
    if not prior:
        raise ValueError("Connect prior training and evaluation records to Prior data.")
    prior_coverage = {"recordings": len(prior), "speaker_recordings": sum(bool(row.get("speaker_id")) for row in prior),
                      "pcm_recordings": sum(bool(row.get("pcm_sha256")) for row in prior)}
    prior_pcm = {row["pcm_sha256"] for row in prior if row.get("pcm_sha256")}
    rows = [{**row, "dataset_source_name": name} for name, source in bindings.items()
            for row in read_rows(source, "test") if row.get("language") in languages]
    if any(any(not isinstance(row.get(key), str) or not row[key].strip()
               for key in ["source", "source_id", "text", "language", "audio_path"]) for row in rows):
        raise ValueError("Prepare complete speech records with nonempty text before this block.")
    rows, rejected = protect_training(rows, prior)
    del prior
    source_roots = {name: Path(source["path"]).resolve() for name, source in bindings.items()}
    exclusions, selected = Counter(rejected), []
    counts, speakers = Counter(), Counter()
    seen_pcm, seen_text = set(), set()
    ordered = sorted(rows, key=lambda row: hashlib.sha256(
        (str(seed) + ":" + row["dataset_source_name"] + ":" + (row.get("recording_id") or row["source_id"])).encode()).digest())
    for row in ordered:
        if stopped():
            raise InterruptedError("speech confirmation preparation stopped")
        language, speaker = row["language"], row.get("speaker_id")
        if counts[language] >= maximum or (speaker and speakers[speaker] >= per_speaker):
            continue
        text = normalize(row["text"])
        if not text or text in seen_text:
            exclusions["empty_text" if not text else "duplicate_text"] += 1
            continue
        root = source_roots[row["dataset_source_name"]]
        audio = (root / row["audio_path"]).resolve()
        if not audio.is_relative_to(root):
            raise ValueError("Confirmation audio leaves its source dataset.")
        pcm, rate = sf.read(audio, dtype="float32", always_2d=True)
        if rate != 16000 or pcm.shape[1] != 1 or not len(pcm) or not np.isfinite(pcm).all():
            raise ValueError("Prepare nonempty mono 16 kHz audio before this block.")
        # Older sources use either float32 or int16 PCM identities. Compare both
        # without inventing a speaker identity where the source has none.
        fingerprints = {hashlib.sha256(pcm.tobytes()).hexdigest(), hashlib.sha256(
            (np.clip(pcm, -1, 32767 / 32768) * 32768).astype("<i2").tobytes()).hexdigest()}
        if fingerprints & prior_pcm or fingerprints & seen_pcm:
            exclusions["prior_or_duplicate_pcm"] += 1
            continue
        selected.append(row)
        counts[language] += 1
        if speaker:
            speakers[speaker] += 1
        seen_pcm.update(fingerprints)
        seen_text.add(text)
        if len(selected) % 100 == 0:
            emit("metrics", phase="preparing-confirmation", recordings=dict(counts), exclusions=dict(exclusions))
    measured_counts = {language: counts[language] for language in languages}
    emit("metrics", phase="preparing-confirmation", recordings=measured_counts, exclusions=dict(exclusions))
    if any(counts[language] < minimum for language in languages):
        raise ValueError("Connect more unseen test recordings. Retained by language: " + json.dumps(measured_counts, sort_keys=True) + "; required per language: " + str(minimum))
    splits = {"train": [], "validation": [], "test": selected}
    coverage = {language: {"recordings": counts[language],
                "known_speaker_recordings": sum(bool(row.get("speaker_id")) for row in selected if row["language"] == language),
                "known_speakers": len({row["speaker_id"] for row in selected if row["language"] == language and row.get("speaker_id")})}
                for language in languages}
    quality = {"valid": True, "purpose": "confirmation", "splits": {key: len(rows) for key, rows in splits.items()},
               "training_rows": 0, "selection_rows": 0, "excluded_dataset_ids": [source["sha256"] for source in previous],
               "exclusions": dict(exclusions), "language_coverage": coverage,
               "prior_identity_coverage": prior_coverage, "known_speaker_id_overlap_excluded": True,
               "speaker_separation_verified": prior_coverage["speaker_recordings"] == prior_coverage["recordings"]
                   and all(info["known_speaker_recordings"] == info["recordings"] for info in coverage.values()),
               "pcm_overlap_verified": prior_coverage["pcm_recordings"] == prior_coverage["recordings"],
               "pcm_identity_formats": ["float32", "int16"], "sampling": params}
    output = publish_mixture(value, previous[0], bindings, {name: 1 for name in bindings}, splits, quality, params["version"])
    return {**output, "inspection": quality}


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
    addition_names = []
    for requested_name, source in zip(names, additions):
        if any(bound["sha256"] == source["sha256"] for bound in bindings.values()):
            raise ValueError("this additional training version is already connected")
        name = requested_name
        if name in bindings:
            name += "-" + source["sha256"][:12]
        if name in bindings:
            raise ValueError("additional training version name conflicts with an existing source")
        if any(read_rows(source, split) for split in dict.fromkeys(["validation", "test", *source.get("splits", {})]) if split != "train"):
            raise ValueError("additional speech data must contain training rows only")
        rows = read_rows(source, "train")
        if not rows:
            raise ValueError("additional speech source has no training rows")
        bindings[name], weights[name] = source, supplied[requested_name]
        addition_names.append(name)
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
    if any(not any(row["dataset_source_name"] == name for row in unique) for name in addition_names):
        raise ValueError("an additional source has no distinct protected training rows")
    splits["train"] = unique
    quality = {"valid": True, "splits": {split: len(rows) for split, rows in splits.items()},
               "base_dataset": base["sha256"], "training_exclusions": exclusions, "duplicate_training_pcm": duplicates,
               "held_out_partitions_preserved": True, "vocabulary_policy": "preserve",
               "additional_source_names": {source["sha256"]: name for source, name in zip(additions, addition_names)},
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
    elif value["operation"] == "confirmation":
        result({"dataset": confirmation(value)})
    else:
        raise ValueError("unsupported speech input operation")


if __name__ == "__main__":
    main()

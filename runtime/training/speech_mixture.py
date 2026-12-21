"""Version references, split protection and sampling for speech mixtures."""
import json
import math
from collections import Counter
from pathlib import Path

from progress import atomic_json
from speech_dataset import digest, publish_archive, verify_speech_records, write_rows
from speech_text import normalize


def verify_source(source, progress=None):
    root = Path(source["dataset_root"]).resolve()
    reference = source["dataset_artifact"]
    marker = root / "dataset-version.json"
    if digest(marker, progress=progress) != reference["manifest_sha256"]:
        raise ValueError("source version checksum mismatch: " + source["name"])
    manifest = json.loads(marker.read_text())
    if manifest["version"] != reference["version"] or not manifest["quality"]["valid"]:
        raise ValueError("invalid source version: " + source["name"])
    from input_verification import verify_files
    verify_files(root, manifest["files"], reference["manifest_sha256"], progress)
    verify_speech_records(root, manifest, progress)
    return root


def protect_training(train, held_out, *, exclude_speakers=True):
    """Keep official held-outs intact; remove every known kind of training overlap."""
    keys = ["pcm_sha256", "speaker_id"] if exclude_speakers else ["pcm_sha256"]
    held = {key: {row[key] for row in held_out if row.get(key)} for key in keys}
    ids = {(row["source"], row["source_id"]) for row in held_out}
    texts = {normalize(row["text"]) for row in held_out}
    kept, rejected = [], Counter()
    for row in train:
        reason = next((key for key in keys if row.get(key) in held[key]), None)
        if reason is None and (row["source"], row["source_id"]) in ids:
            reason = "source_id"
        if reason is None and normalize(row["text"]) in texts:
            reason = "text"
        if reason:
            rejected[reason] += 1
        else:
            kept.append(row)
    return kept, dict(rejected)


def prepare_mixture(job, progress, *, publish_package=True, initial_words=None):
    root = Path(job["output_root"])
    recipe = job["training_config"]["dataset_recipe"]
    sources = recipe["sources"]
    names = [source["name"] for source in sources]
    if (not sources or any(not isinstance(name, str) or not name.strip() for name in names)
            or len(set(names)) != len(names)
            or any(not isinstance(source["sampling_weight"], (int, float))
                   or not math.isfinite(source["sampling_weight"]) or source["sampling_weight"] <= 0 for source in sources)):
        raise ValueError("mixture requires distinct sources with positive weights")
    dictionaries = [source for source in sources if source.get("vocabulary")]
    if len(dictionaries) != 1:
        raise ValueError("mixture requires exactly one source dictionary")
    vocabulary_source = dictionaries[0]
    from executors.quality_evidence import sampled_split
    sampled = set()
    splits, source_info = {}, []
    for source in sources:
        progress.emit("events", phase="verifying-source", source=source["name"])
        source_root = verify_source(source, progress)
        source_quality = json.loads((source_root / "dataset-version.json").read_text())["quality"]
        for split in source.get("splits", ["train", "validation", "test"]):
            if sampled_split(source_quality, split):
                sampled.add(split)
            with (source_root / (split + ".jsonl")).open(encoding="utf-8") as stream:
                for line in stream:
                    row = json.loads(line)
                    splits.setdefault(split, []).append({**row, "dataset_source_name": source["name"]})
        source_info.append({**{key: value for key, value in source.items() if key != "dataset_root"},
                            "storage_dataset_root": str(source_root)})
    held = [row for split, rows in splits.items() if split != "train" for row in rows]
    splits["train"], exclusions = protect_training(splits["train"], held)
    words = list(initial_words) if initial_words is not None else json.loads((Path(vocabulary_source["dataset_root"]) / "words.json").read_text())
    vocabulary = set(words)
    policy = recipe.get("vocabulary_policy", "preserve")
    if policy not in {"preserve", "extend"}:
        raise ValueError("unknown mixture vocabulary policy")
    if policy == "extend":
        training_words = Counter(word for row in splits["train"] for word in normalize(row["text"]).split())
        additions = [word for word, _ in training_words.most_common()]
        from wordfreq import iter_wordlist
        from speech_dataset import retain_wordfreq_licences
        for language in recipe.get("vocabulary_languages", []):
            additions.extend(iter_wordlist(language, wordlist="large"))
        limit = int(recipe.get("vocabulary_max_additions", 100000))
        if limit < 1:
            raise ValueError("vocabulary extension needs a positive word limit")
        added = 0
        for candidate in additions:
            word = normalize(candidate)
            if word and " " not in word and word not in vocabulary:
                words.append(word); vocabulary.add(word); added += 1
                if added == limit: break
        if recipe.get("vocabulary_languages"):
            retain_wordfreq_licences(root)
    summary = {}
    for split, rows in splits.items():
        write_rows(root / (split + ".jsonl"), rows)
        summary[split] = {}
        for name in names:
            selected = [row for row in rows if row["dataset_source_name"] == name]
            tokens = Counter(word for row in selected for word in normalize(row["text"]).split())
            summary[split][name] = {"rows": len(selected), "hours": sum(row["duration_seconds"] for row in selected) / 3600,
                "speakers": len({row["speaker_id"] for row in selected}) if selected and all(row.get("speaker_id") for row in selected) else None,
                "oov_rate": sum(count for word, count in tokens.items() if word not in vocabulary) / max(1, tokens.total())}
    quality = {"valid": True, "splits": summary, "sampled_splits": sorted(sampled), "training_exclusions": exclusions,
               "official_evaluation_sets_preserved": True, "word_count": len(words), "vocabulary_policy": policy}
    atomic_json(root / "quality.json", quality)
    atomic_json(root / "sources.json", {"sources": source_info, "sampling_unit": "example", "recipe": recipe.get("training", {})})
    atomic_json(root / "words.json", words)
    files = [{"path": str(path.relative_to(root)), "size_bytes": path.stat().st_size, "sha256": digest(path)}
             for path in sorted(root.rglob("*")) if path.is_file() and (path.relative_to(root).parts[0] == "licenses" or path.name in
             {"words.json", "sources.json", "quality.json", *(split + ".jsonl" for split in splits)})]
    atomic_json(root / "dataset-version.json", {"format": "naim-speech-mixture-v1", "storage_node_name": job["node_name"],
                "version": recipe["version"], "sources": source_info, "files": files, "quality": quality})
    if publish_package:
        publish_archive(job, progress)


def validate_mixture_sources(job, progress=None):
    """Verify local copies and bind them to the immutable mixture descriptor."""
    config = job["training_config"]
    sources = config.get("dataset_sources", [])
    if not sources:
        return
    descriptor = json.loads((Path(config["dataset_root"]) / "sources.json").read_text())["sources"]
    expected = {source["name"]: source for source in descriptor}
    if {source["name"] for source in sources} != set(expected):
        raise ValueError("mixture source list differs from its version")
    for index, source in enumerate(sources):
        if progress:
            progress.emit("events", phase="verifying-source", file=source["name"],
                          source_file_index=index + 1, source_file_count=len(sources))
        selected = expected[source["name"]]
        if any(source[key] != selected[key] for key in ["dataset_artifact", "sampling_weight"]):
            raise ValueError("mixture source reference or weight differs from its version")
        stamp = Path(job["output_root"]) / ("verified-source-" + str(index) + ".json")
        identity = {"source": source, "assignment_id": job.get("assignment_id")}
        if not stamp.exists() or json.loads(stamp.read_text()) != identity:
            if source.get("cache_root"):
                from speech_dataset import materialize
                child_output = Path(job["output_root"]) / ("source-input-" + str(index))
                child_output.mkdir(exist_ok=True)
                child = {**job, "output_root": str(child_output), "dataset_source": "train.jsonl",
                         "training_config": {"dataset_root": source["cache_root"], "dataset_artifact": source["dataset_artifact"]}}
                materialize(child, progress)
                if Path(child["training_config"]["dataset_root"]).resolve() != Path(source["dataset_root"]).resolve():
                    raise ValueError("source working root differs from its verified cache")
            else:
                verify_source(source, progress)
            atomic_json(stamp, identity)

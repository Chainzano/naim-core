"""Prepare bounded official Common Voice training audio with protected checks."""
from collections import Counter, defaultdict
from contextlib import ExitStack
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import tarfile

from artifact_transfer import safe_relative
from executor_sdk import artifact, checksum, emit, request, result, stopped
from executors.framework_support import checked_input
from executors.speech_corpus import metadata, recording_samples
from executors.speech_inputs import read_rows
from progress import atomic_json
from speech_dataset import write_rows
from speech_mixture import protect_training
from speech_text import normalize


def speaker_order(rows, seed, maximum):
    """Visit each speaker once per round, with stable seeded ordering."""
    def order(value):
        return hashlib.sha256((str(seed) + ":" + value).encode()).digest()
    groups = defaultdict(list)
    for row in rows:
        groups[row["speaker_id"]].append(row)
    groups = [sorted(groups[key], key=lambda row: order(row["source_id"]))[:maximum]
              for key in sorted(groups, key=order)]
    from itertools import zip_longest
    for group in zip_longest(*groups):
        yield from (row for row in group if row is not None)


def prepare(value):
    import soundfile as sf
    parameters = value["parameters"]
    hours = parameters["max_train_hours"]
    maximum = parameters["max_recordings_per_speaker"]
    if isinstance(hours, bool) or not isinstance(hours, (int, float)) or not math.isfinite(hours) or hours <= 0:
        raise ValueError("Common Voice training needs a finite positive hour limit per language")
    if isinstance(maximum, bool) or not isinstance(maximum, int) or maximum < 1:
        raise ValueError("Common Voice training needs a positive recording limit per speaker")
    source, checks = [checked_input(value, key) for key in ["source", "checks"]]
    origin = source.get("provenance", {})
    if not re.fullmatch(r"[a-f0-9]{40}", origin.get("revision", "")):
        raise ValueError("speech corpus needs an immutable repository revision")
    root = Path(source["path"])
    if not (root / "README.md").is_file():
        raise ValueError("retain the pinned source card with Common Voice training data")
    target = Path(value["output_root"]) / "speech"
    (target / "audio").mkdir(parents=True)
    languages = parameters["languages"]
    held = [row for split in dict.fromkeys(["validation", "test", *checks.get("splits", {})])
            if split != "train" for row in read_rows(checks, split)]
    if not held:
        raise ValueError("connect nonempty protected speech checks before preparing training audio")
    files, training = [], []
    for language in languages:
        for split in ["dev", "test", "train"]:
            rows = metadata(root, language, split)
            relative = Path("transcript") / safe_relative(language) / (split + ".tsv")
            files.append({"path": relative.as_posix(), "sha256": checksum(root / relative)})
            records = [{"text": normalize(row["sentence"]), "original_text": row["sentence"],
                        "language": language, "source": "common-voice", "source_id": language + "/" + safe_relative(row["path"]).name,
                        "speaker_id": "common-voice:" + row["client_id"], "name": safe_relative(row["path"]).name,
                        "subset": "common-voice-" + language + "-" + split} for row in rows]
            (training if split == "train" else held).extend(records)
    if len({row["source_id"] for row in training}) != len(training):
        raise ValueError("duplicate Common Voice training recording identity")
    exclusions = Counter()
    valid_training = []
    for row in training:
        if not row["text"]:
            exclusions[row["language"] + ":empty_transcript"] += 1
        else:
            valid_training.append(row)
    eligible, rejected = protect_training(valid_training, held)
    exclusions.update(rejected)
    held_pcm = {row["pcm_sha256"] for row in held if row.get("pcm_sha256")}
    seen = set(held_pcm)
    prepared, summary = [], {}
    for language in languages:
        with ExitStack() as stack:
            indexed = {}
            shards = sorted((root / "audio" / safe_relative(language) / "train").glob("*.tar"))
            if not shards:
                raise ValueError("no training audio shards for " + language)
            for shard in shards:
                archive = stack.enter_context(tarfile.open(shard, "r:*"))
                files.append({"path": shard.relative_to(root).as_posix(), "sha256": checksum(shard)})
                for member in archive:
                    if stopped():
                        raise InterruptedError("speech training source preparation stopped")
                    name = safe_relative(member.name).name
                    if member.isdir():
                        continue
                    if not member.isfile():
                        raise ValueError("speech corpus archives must contain regular files only")
                    if name in indexed:
                        raise ValueError("recording occurs in several training audio shards")
                    indexed[name] = archive, member
                emit("metrics", phase="indexing-speech-training", language=language,
                     source_file=shard.name, indexed_recordings=len(indexed))
            rows = [row for row in eligible if row["language"] == language]
            exclusions[language + ":outside_connected_shards"] += sum(row["name"] not in indexed for row in rows)
            available = [row for row in rows if row["name"] in indexed]
            seconds, selected = 0, []
            for row in speaker_order(available, parameters["sample_seed"], maximum):
                if stopped():
                    raise InterruptedError("speech training source preparation stopped")
                if seconds >= hours * 3600:
                    break
                archive, member = indexed[row["name"]]
                with archive.extractfile(member) as stream:
                    info = sf.info(stream)
                    if info.frames / info.samplerate > hours * 3600 - seconds + 1 / 16000:
                        exclusions[language + ":hour_limit"] += 1
                        continue
                    stream.seek(0)
                    samples = recording_samples(stream, row["name"])
                duration = len(samples) / 16000
                if seconds + duration > hours * 3600:
                    exclusions[language + ":hour_limit"] += 1
                    continue
                identity = hashlib.sha256(samples.tobytes()).hexdigest()
                if identity in seen:
                    exclusions[language + (":held_out_pcm" if identity in held_pcm else ":duplicate_pcm")] += 1
                    continue
                seen.add(identity)
                relative = "audio/" + identity + ".wav"
                sf.write(target / relative, samples, 16000, subtype="PCM_16")
                selected.append({**{key: item for key, item in row.items() if key != "name"},
                    "audio_path": relative, "pcm_sha256": identity, "sha256": checksum(target / relative),
                    "duration_seconds": duration, "sample_rate": 16000})
                seconds += duration
                if len(selected) % 100 == 0:
                    emit("metrics", phase="preparing-speech-training", language=language,
                         prepared_rows=len(selected), prepared_hours=seconds / 3600)
            if not selected:
                raise ValueError("Common Voice training left no eligible recordings for " + language)
            summary[language] = {"rows": len(selected), "hours": seconds / 3600,
                                 "speakers": len({row["speaker_id"] for row in selected}),
                                 "available_rows": len(available)}
            emit("metrics", phase="preparing-speech-training", language=language,
                 prepared_rows=len(selected), prepared_hours=seconds / 3600)
            prepared.extend(selected)
    quality = {"training": summary, "exclusions": dict(exclusions),
               "protected_checks": checks["sha256"], "sampling": parameters,
               "official_training_only": True, "remote_code_executed": False}
    return publish_training(value, target, source, checks, prepared, quality,
        "common-voice-training-" + source["sha256"][:16], "common-voice-training-" + "-".join(languages), files, source)


def publish_training(value, target, source, checks, prepared, quality, version, source_name, files, card):
    """Publish native training rows and source evidence with no transfer archive."""
    splits = {"train": len(prepared), "validation": 0, "test": 0}
    protected = [item["sha256"] for item in (checks if isinstance(checks, list) else [checks])]
    quality = {**quality, "valid": True, "splits": splits, "protected_checks": protected}
    write_rows(target / "train.jsonl", prepared)
    for split in ["validation", "test"]:
        write_rows(target / (split + ".jsonl"), [])
    atomic_json(target / "words.json", ["<unk>"])
    atomic_json(target / "quality.json", quality)
    atomic_json(target / "sources.json", {"source_artifact_id": source["sha256"], "provenance": source.get("provenance", {}),
                                         "source_card_artifact_id": card["sha256"],
                                         "source_files": files, "protected_checks": protected})
    (target / "licenses").mkdir()
    shutil.copyfile(Path(card["path"]) / "README.md", target / "licenses/source-README.md")
    atomic_json(target / "dataset-version.json", {"format": "naim-speech-dataset-v1",
        "version": version, "storage_node_name": value["node_name"],
        "quality": quality, "files": artifact("dataset", target)["files"]})
    return artifact("dataset", target, format="naim-speech-dataset-v1", splits=splits, inspection=quality,
                    source_name=source_name,
                    native_manifest_sha256=checksum(target / "dataset-version.json"))


def main():
    value = request()
    value["node_name"] = os.environ["NAIM_EXECUTOR_NODE"]
    result({"dataset": prepare(value)})


if __name__ == "__main__":
    main()

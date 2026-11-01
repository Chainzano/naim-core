"""Prepare bounded training audio from checked JSONL corpus manifests."""
from collections import Counter
import hashlib
import json
import math
import os
from pathlib import Path

from artifact_transfer import safe_relative
from executor_sdk import checksum, emit, request, result, stopped
from executors.framework_support import checked_input
from executors.speech_corpus import recording_samples
from executors.speech_corpus_training import publish_training
from executors.speech_inputs import read_rows
from speech_mixture import protect_training
from speech_text import normalize


def prepare(value):
    import soundfile as sf
    source, checks, card = [checked_input(value, key) for key in ["source", "checks", "source_card"]]
    root = Path(source["path"]).resolve()
    separate_manifests = "manifests" in value["inputs"]
    metadata = checked_input(value, "manifests") if separate_manifests else source
    metadata_root = Path(metadata["path"]).resolve()
    config = value["parameters"]
    prefix = safe_relative(config.get("audio_path_prefix", ""))
    maximum = config["max_train_hours"]
    if isinstance(maximum, bool) or not isinstance(maximum, (int, float)) or not math.isfinite(maximum) or maximum <= 0:
        raise ValueError("set a finite positive training-hour limit")
    if not checks or len({item["sha256"] for item in checks}) != len(checks):
        raise ValueError("connect each prior speech dataset once")
    prior_training = [row for item in checks for row in read_rows(item, "train")]
    held_out = [row for item in checks for split in dict.fromkeys(["validation", "test", *item.get("splits", {})])
                if split != "train" for row in read_rows(item, split)]
    if not prior_training and not held_out:
        raise ValueError("connect prior speech partitions before preparing additional training")
    rows, files, identities = [], [], set()
    source_exclusions = Counter()
    for manifest in config["manifest_files"]:
        path = metadata_root / safe_relative(manifest)
        if not path.resolve().is_relative_to(metadata_root) or not path.is_file():
            raise ValueError("training manifests must stay inside their checked source")
        files.append({"path": manifest, "sha256": checksum(path), "artifact_id": metadata["sha256"]})
        with path.open(encoding="utf-8") as reader:
            for index, line in enumerate(reader):
                if stopped():
                    raise InterruptedError("training manifest preparation stopped")
                if not line.strip(): continue
                item = json.loads(line)
                original = str(item[config["audio_column"]])
                relative = safe_relative(original)
                if prefix.parts:
                    if prefix not in relative.parents:
                        source_exclusions["outside_audio_prefix"] += 1
                        continue
                    relative = relative.relative_to(prefix)
                if config["audio_suffix"]:
                    relative = relative.with_suffix(config["audio_suffix"])
                audio = (root if separate_manifests else path.parent) / relative
                if not audio.resolve().is_relative_to(root) or not audio.is_file():
                    raise ValueError("manifest audio is missing or outside its source: " + original)
                identity = str(audio.relative_to(root))
                if identity in identities:
                    raise ValueError("training manifests repeat an audio file")
                identities.add(identity)
                text = normalize(item[config["text_column"]])
                rows.append({"source": config["source_name"], "source_id": identity, "language": config["language"],
                    "speaker_id": item.get(config["speaker_column"]) if config["speaker_column"] else None,
                    "text": text, "original_text": item[config["text_column"]], "audio_path": identity})
                if index % 10000 == 0:
                    emit("metrics", phase="source-metadata", records_seen=len(rows), manifest=manifest)
    rows, exclusions = protect_training(rows, held_out)
    # Existing training speakers can supply new utterances. Held-out speakers
    # remain excluded; prior training recordings and text remain protected.
    rows, training_exclusions = protect_training(rows, prior_training, exclude_speakers=False)
    seen = {row["pcm_sha256"] for row in prior_training + held_out if row.get("pcm_sha256")}
    rejected = Counter(source_exclusions)
    rejected.update(exclusions)
    rejected.update({"prior_training:" + key: count for key, count in training_exclusions.items()})
    emit("metrics", phase="protecting-training", retained_rows=len(rows), exclusions=dict(rejected))
    target = Path(value["output_root"]) / "speech"
    (target / "audio").mkdir(parents=True)
    prepared, seconds = [], 0
    seed = str(config["sample_seed"])
    for index, row in enumerate(sorted(rows, key=lambda row: hashlib.sha256((seed + ":" + row["source_id"]).encode()).digest())):
        if stopped():
            raise InterruptedError("training audio preparation stopped")
        if not row["text"]:
            rejected["empty_transcript"] += 1
            continue
        path = root / row["audio_path"]
        with path.open("rb") as stream:
            samples = recording_samples(stream, str(path))
        duration = len(samples) / 16000
        if duration > config["max_audio_seconds"]:
            rejected["audio_duration"] += 1
            continue
        if seconds + duration > maximum * 3600:
            rejected["hour_limit"] += 1
            continue
        pcm = hashlib.sha256(samples.tobytes()).hexdigest()
        if pcm in seen:
            rejected["duplicate_pcm"] += 1
            continue
        seen.add(pcm)
        relative = "audio/" + pcm + ".wav"
        sf.write(target / relative, samples, 16000, subtype="PCM_16")
        prepared.append({**row, "audio_path": relative, "pcm_sha256": pcm, "sha256": checksum(target / relative),
                         "sample_rate": 16000, "duration_seconds": duration, "subset": config["source_name"] + "-train"})
        seconds += duration
        if len(prepared) % 100 == 0:
            emit("metrics", phase="preparing-audio", rows_done=len(prepared), rows_examined=index + 1,
                 total_rows=len(rows), audio_seconds=seconds)
        if seconds >= maximum * 3600 - 1:
            break
    if not prepared:
        raise ValueError("No new training recordings remain after overlap removal. Exclusions: " + json.dumps(dict(rejected), sort_keys=True))
    quality = {"declared_training_only": True, "protected_checks": [item["sha256"] for item in checks], "exclusions": dict(rejected),
        "metadata_artifact_id": metadata["sha256"],
        "speaker_policy": "Allow new recordings from prior training speakers; exclude all known held-out speakers.",
        "training": {config["language"]: {"rows": len(prepared), "hours": seconds / 3600,
            "known_speakers": len({row["speaker_id"] for row in prepared if row.get("speaker_id")}),
            "unknown_speaker_rows": sum(not row.get("speaker_id") for row in prepared)}}, "sampling": config,
        "audio_identity_scope": "Exact decoded PCM, known source identities and normalized transcript exclusions; no complete speaker proof when IDs are missing."}
    return publish_training(value, target, source, checks, prepared, quality, config["version"], config["source_name"], files, card)


def main():
    value = request()
    value["node_name"] = os.environ["NAIM_EXECUTOR_NODE"]
    result({"dataset": prepare(value)})


if __name__ == "__main__":
    main()

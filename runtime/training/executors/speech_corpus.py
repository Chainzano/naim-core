"""Prepare official Common Voice development and test files without remote code."""
from collections import Counter
import csv
from fractions import Fraction
import hashlib
import json
import os
from pathlib import Path
import tarfile

from artifact_transfer import safe_relative, verify
from executor_sdk import artifact, checksum, emit, request, result, stopped
from progress import atomic_json


def metadata(root, language, split):
    path = root / "transcript" / safe_relative(language) / (split + ".tsv")
    with path.open(encoding="utf-8", newline="") as stream:
        rows = list(csv.DictReader(stream, delimiter="\t"))
    if not rows or not {"client_id", "sentence", "path"}.issubset(rows[0]):
        raise ValueError("speech corpus metadata needs speaker, transcript and recording fields")
    if any(not all(row.get(key, "").strip() for key in ["client_id", "sentence", "path"]) for row in rows):
        raise ValueError("speech corpus metadata has an empty speaker, transcript or recording identity")
    return rows


def recording_samples(stream, name):
    import numpy as np
    import soundfile as sf
    from scipy.signal import resample_poly
    pcm, rate = sf.read(stream, dtype="float32", always_2d=True)
    if not len(pcm) or not np.isfinite(pcm).all():
        raise ValueError("speech corpus audio is empty or invalid: " + name)
    pcm = pcm.mean(axis=1)
    if rate != 16000:
        ratio = Fraction(16000, rate)
        pcm = resample_poly(pcm, ratio.numerator, ratio.denominator)
    return (np.clip(pcm, -1, 32767 / 32768) * 32768).astype("<i2")


def prepare(value):
    import soundfile as sf
    from speech_text import normalize
    from speech_dataset import write_rows

    source = value["inputs"]["source"]
    verify(source)
    origin = source.get("provenance", {})
    if not origin.get("revision") or len(origin["revision"]) != 40:
        raise ValueError("speech corpus needs an immutable repository revision")
    root = Path(source["path"])
    target = Path(value["output_root"]) / "speech"
    (target / "audio").mkdir(parents=True)
    languages = value["parameters"]["languages"]
    records, test_speakers = {}, set()
    for language in languages:
        for split, source_split in [("test", "test"), ("validation", "dev")]:
            rows = metadata(root, language, source_split)
            records[(language, split)] = rows
            if split == "test":
                test_speakers.update(row["client_id"] for row in rows if row["client_id"])
    splits = {"train": [], "validation": [], "test": []}
    exclusions, source_files, seen = Counter(), [], set()
    for split in ["test", "validation"]:
        for language in languages:
            source_split = "test" if split == "test" else "dev"
            rows = records[(language, split)]
            by_name = {}
            for row in rows:
                name = safe_relative(row["path"]).name
                if name in by_name:
                    raise ValueError("duplicate Common Voice recording identity")
                by_name[name] = row
            remaining = set(by_name)
            shards = sorted((root / "audio" / language / source_split).glob("*.tar"))
            if not shards:
                raise ValueError("no audio shards for " + language + "/" + source_split)
            for shard in shards:
                source_files.append({"path": shard.relative_to(root).as_posix(), "sha256": checksum(shard)})
                with tarfile.open(shard, "r:*") as archive:
                    for member in archive:
                        if stopped():
                            raise InterruptedError("speech corpus preparation stopped")
                        name = safe_relative(member.name).name
                        if member.isdir():
                            continue
                        if not member.isfile():
                            raise ValueError("speech corpus archives must contain regular files only")
                        if name not in by_name:
                            continue
                        if name not in remaining:
                            raise ValueError("recording occurs in several audio shards")
                        remaining.remove(name)
                        row = by_name[name]
                        if split == "validation" and row["client_id"] in test_speakers:
                            exclusions[language + ":development_test_speaker"] += 1
                            continue
                        text = normalize(row["sentence"])
                        if not text:
                            raise ValueError("speech corpus transcript is empty")
                        with archive.extractfile(member) as stream:
                            samples = recording_samples(stream, name)
                        identity = hashlib.sha256(samples.tobytes()).hexdigest()
                        if identity in seen:
                            exclusions[language + ":duplicate_pcm"] += 1
                            continue
                        seen.add(identity)
                        relative = "audio/" + identity + ".wav"
                        destination = target / relative
                        sf.write(destination, samples, 16000, subtype="PCM_16")
                        splits[split].append({"audio_path": relative, "text": text, "original_text": row["sentence"],
                            "language": language, "source": "common-voice", "source_id": language + "/" + name,
                            "speaker_id": "common-voice:" + row["client_id"] if row["client_id"] else None,
                            "subset": "common-voice-" + language + "-" + source_split, "pcm_sha256": identity,
                            "sha256": checksum(destination), "duration_seconds": len(samples) / 16000, "sample_rate": 16000})
                        if len(splits[split]) % 100 == 0:
                            emit("metrics", phase="preparing-speech-corpus", split=split, language=language, prepared_rows=len(splits[split]))
            if remaining:
                raise ValueError(f"speech corpus is missing {len(remaining)} recordings for {language}/{source_split}")
    for language in languages:
        for split in ["validation", "test"]:
            if not any(row["language"] == language for row in splits[split]):
                raise ValueError("speech corpus has an empty language partition")
    for split, rows in splits.items():
        write_rows(target / (split + ".jsonl"), rows)
    atomic_json(target / "words.json", ["<unk>"])
    quality = {"valid": True, "splits": {key: len(rows) for key, rows in splits.items()},
               "exclusions": dict(exclusions), "selection_data": "official dev", "acceptance_data": "official test",
               "training_rows": 0, "remote_code_executed": False, "source": origin, "source_files": source_files}
    atomic_json(target / "quality.json", quality)
    atomic_json(target / "sources.json", {"source_artifact_id": source["sha256"], "provenance": origin})
    (target / "licenses").mkdir()
    import shutil
    for name in ["README.md", "common_voice_17_0.py"]:
        if (root / name).is_file():
            shutil.copyfile(root / name, target / "licenses" / name)
    version = source["sha256"][:16] + "-speech-evaluation"
    measured = artifact("dataset", target)
    atomic_json(target / "dataset-version.json", {"format": "naim-speech-dataset-v1", "version": version,
                "storage_node_name": value["node_name"], "quality": quality, "files": measured["files"]})
    return artifact("dataset", target, format="naim-speech-dataset-v1", splits=quality["splits"],
                    inspection=quality, columns=["audio_path", "text", "language", "speaker_id"],
                    native_manifest_sha256=checksum(target / "dataset-version.json"))


def main():
    value = request()
    value["node_name"] = os.environ["NAIM_EXECUTOR_NODE"]
    result({"dataset": prepare(value)})


if __name__ == "__main__":
    main()

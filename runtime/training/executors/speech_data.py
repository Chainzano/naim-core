"""Convert checked record datasets to the native speech training contract."""
from collections import Counter
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import tarfile

from artifact_transfer import safe_relative, verify
from executor_sdk import artifact, checksum, emit, stopped
from progress import atomic_json


def convert(value, output_root):
    import numpy as np
    import soundfile as sf
    from scipy.signal import resample_poly
    from speech_dataset import check_splits, read_normalized_audio
    from speech_text import normalize

    source = value["inputs"]["dataset"]
    verify(source)
    source_root = Path(source["path"])
    params = value["parameters"]
    target = Path(output_root) / "speech"
    (target / "audio").mkdir(parents=True)
    splits, vocabulary = {}, Counter()
    for split in ["train", "validation", "test"]:
        rows, seen_audio = [], set()
        with (source_root / (split + ".jsonl")).open(encoding="utf-8") as stream:
            for index, line in enumerate(stream):
                if stopped():
                    raise InterruptedError("speech dataset conversion stopped")
                row = json.loads(line)
                audio = row[params["audio_column"]]
                audio = audio["path"] if isinstance(audio, dict) else audio
                path = source_root / safe_relative(audio)
                if path.is_symlink() or not path.resolve().is_relative_to(source_root.resolve()):
                    raise ValueError("speech media must stay in the source artifact")
                pcm, rate = read_normalized_audio(path)
                pcm = pcm.mean(axis=1)
                if rate != 16000:
                    ratio = Fraction(16000, rate)
                    pcm = resample_poly(pcm, ratio.numerator, ratio.denominator)
                text = normalize(row[params["text_column"]])
                language = row.get(params.get("language_column", "")) or params.get("language")
                if not text or not isinstance(language, str) or not language.strip() or not len(pcm):
                    raise ValueError("every speech row needs audio, transcript and language")
                # Match the native dataset duplicate identity: decoded int16 PCM.
                pcm = np.clip(pcm, -1, 32767 / 32768)
                samples = (pcm * 32768).astype("int16")
                identity = hashlib.sha256(samples.tobytes()).hexdigest()
                if identity in seen_audio:
                    raise ValueError("duplicate audio within a speech split")
                seen_audio.add(identity)
                relative = "audio/" + identity + ".wav"
                destination = target / relative
                if not destination.exists():
                    sf.write(destination, samples, 16000, subtype="PCM_16")
                rows.append({"audio_path": relative, "text": text, "language": language,
                             "source_id": str(row.get("source_id", f"{split}:{index}")),
                             "speaker_id": row.get(params.get("speaker_column", ""), ""),
                             "subset": row.get("subset", split), "source": str(row.get("source_group") or row.get("dataset_source_name") or row.get("source") or "source"),
                             "sample_rate": 16000, "duration_seconds": len(samples) / 16000,
                             "sha256": checksum(destination), "pcm_sha256": identity})
                if split == "train":
                    vocabulary.update(text.split())
                if index % 100 == 0:
                    emit("metrics", phase="converting-speech", split=split, prepared_rows=index + 1)
        if not rows:
            raise ValueError("speech splits must be nonempty")
        splits[split] = rows
    duplicate_texts = check_splits(splits)
    from speech_dataset import write_rows
    for split, rows in splits.items():
        write_rows(target / (split + ".jsonl"), rows)
    atomic_json(target / "words.json", ["<unk>"] + [word for word, _ in vocabulary.most_common(params["vocabulary_size"]) if word != "<unk>"])
    quality = {"valid": True, "splits": {key: len(rows) for key, rows in splits.items()},
               "duplicate_texts": duplicate_texts}
    source_manifest = source_root / "dataset.json"
    manifest = json.loads(source_manifest.read_text(encoding="utf-8")) if source_manifest.is_file() else {}
    if "cross_split_matches" not in manifest:
        quality["sampled_splits"] = list(splits)
    quality["source_sampling"] = manifest.get("source_sampling", {})
    quality["split_mode"] = manifest.get("split_mode", "preserve")
    atomic_json(target / "quality.json", quality)
    atomic_json(target / "sources.json", {"source_artifact_id": source["sha256"], "parameters": params})
    measured = artifact("dataset", target)
    version = source["sha256"][:16] + "-speech"
    atomic_json(target / "dataset-version.json", {"format": "naim-speech-dataset-v1", "version": version,
                "storage_node_name": value.get("node_name", ""), "quality": quality, "files": measured["files"]})
    archive = Path(output_root) / "speech.tar"
    with tarfile.open(archive.with_suffix(".partial"), "w") as writer:
        for entry in sorted(target.rglob("*")):
            if entry.is_file():
                if stopped():
                    raise InterruptedError("speech dataset packaging stopped")
                writer.add(entry, arcname=entry.relative_to(target).as_posix(), recursive=False)
    archive.with_suffix(".partial").replace(archive)
    reference = {"storage_node_name": value.get("node_name", ""), "version": version,
                 "archive_path": str(archive), "archive_sha256": checksum(archive),
                 "manifest_sha256": checksum(target / "dataset-version.json")}
    return artifact("dataset", target, format="naim-speech-dataset-v1", columns=["audio_path", "text", "language"],
                    splits=quality["splits"], dataset_artifact=reference, dataset_path=str(target),
                    dataset_sources=[], inspection=quality)

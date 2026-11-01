"""Prepare a versioned speech dataset on its storage node before GPU allocation."""
import concurrent.futures
import hashlib
import json
import os
import shutil
import tarfile
import time
import urllib.request
from collections import Counter
from pathlib import Path

from progress import atomic_json
from speech_text import normalize


def digest(path, algorithm="sha256", progress=None):
    value = hashlib.new(algorithm)
    path = Path(path)
    total, done = path.stat().st_size, 0
    if progress:
        progress.verification_progress(path, done, total)
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(8 * 1024 * 1024), b""):
            value.update(block)
            done += len(block)
            if progress:
                progress.verification_progress(path, done, total)
    return value.hexdigest()


def identity(row):
    return row.get("sha256") or digest(row["audio_path"])


def read_normalized_audio(source):
    import numpy as np
    import soundfile as sf
    # libsndfile does not scale floating WAV samples when dtype=int16 is requested.
    # Always decode to normalized float32 before a representation change.
    pcm, rate = sf.read(source, dtype="float32", always_2d=True)
    if not np.isfinite(pcm).all():
        raise ValueError("audio contains non-finite samples")
    return pcm, rate


def download(url, target, expected_md5, stop=lambda: False):
    """Resume an archive, then check the publisher's digest before extraction."""
    target = Path(target)
    target.parent.mkdir(parents=True, exist_ok=True)
    if target.is_file() and digest(target, "md5") == expected_md5:
        return
    partial = target.with_suffix(target.suffix + ".part")
    for attempt in range(5):
        if stop():
            raise InterruptedError("dataset preparation stopped")
        offset = partial.stat().st_size if partial.exists() else 0
        headers = {"User-Agent": "NAIM-Training/1", **({"Range": f"bytes={offset}-"} if offset else {})}
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=headers), timeout=120) as response:
                append = offset > 0 and response.status == 206
                with partial.open("ab" if append else "wb") as stream:
                    while block := response.read(8 * 1024 * 1024):
                        if stop():
                            raise InterruptedError("dataset preparation stopped")
                        stream.write(block)
            if digest(partial, "md5") != expected_md5:
                partial.unlink()
                raise ValueError(f"archive checksum mismatch: {target.name}")
            partial.replace(target)
            return
        except InterruptedError:
            raise
        except Exception:
            if attempt == 4:
                raise
            time.sleep(min(2 ** attempt, 16))


def extract(archive, destination, text_only=False):
    """Use a staging root; reject traversal, links and special files."""
    destination = Path(destination)
    marker = destination / ".extracted.json"
    archive_sha = digest(archive)
    if marker.exists() and json.loads(marker.read_text())["archive_sha256"] == archive_sha:
        return
    staging = destination.with_name(destination.name + ".partial")
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    with tarfile.open(archive, "r:gz") as source:
        for member in source:
            path = Path(member.name)
            if path.is_absolute() or ".." in path.parts or not (member.isfile() or member.isdir()):
                raise ValueError(f"unsafe archive entry: {member.name}")
            if text_only and not member.name.endswith(".txt"):
                continue
            target = staging / path
            if member.isdir():
                target.mkdir(parents=True, exist_ok=True)
            else:
                target.parent.mkdir(parents=True, exist_ok=True)
                with source.extractfile(member) as reader, target.open("wb") as writer:
                    shutil.copyfileobj(reader, writer)
    atomic_json(staging / ".extracted.json", {"archive_sha256": archive_sha})
    if destination.exists():
        raise ValueError("an incomplete extraction exists outside staging; use a new dataset version")
    staging.replace(destination)


def write_rows(path, rows):
    path = Path(path)
    temporary = path.with_suffix(".jsonl.partial")
    with temporary.open("w", encoding="utf-8") as stream:
        for row in rows:
            stream.write(json.dumps(row, ensure_ascii=False, allow_nan=False) + "\n")
    temporary.replace(path)


def verify_speech_records(root, manifest, progress=None):
    """Bind recording rows to checked files without decoding their audio again."""
    if manifest.get("format") != "naim-speech-dataset-v1":
        return
    root = Path(root)
    files = {entry["path"]: entry for entry in manifest["files"]}
    for name in files:
        if not name.endswith(".jsonl"):
            continue
        seen = set()
        with (root / name).open(encoding="utf-8") as stream:
            for number, line in enumerate(stream, 1):
                if progress and number % 1000 == 1 and progress.should_stop():
                    raise InterruptedError("speech source verification stopped")
                row = json.loads(line)
                # Speech packages also contain text-only punctuation records.
                if "audio_path" not in row:
                    continue
                audio = row["audio_path"]
                location = f"{name}:{number}"
                if audio in seen:
                    raise ValueError("duplicate audio reference: " + location)
                seen.add(audio)
                entry = files.get(audio)
                if entry is None or row.get("sha256") != entry["sha256"]:
                    raise ValueError("audio row checksum differs from its file: " + location)


def scan_librispeech(root, subset, progress=None):
    import soundfile as sf
    rows, rejected = [], []
    for transcript in sorted((root / "sources" / subset).rglob("*.trans.txt")):
        for line in transcript.read_text(encoding="utf-8").splitlines():
            if progress and progress.should_stop():
                raise InterruptedError("speech validation stopped")
            identity, original = line.split(" ", 1)
            audio = transcript.parent / (identity + ".flac")
            try:
                info = sf.info(audio)
                # Decode the entire file. A valid header alone does not prove a valid recording.
                pcm, rate = sf.read(audio, dtype="int16", always_2d=True)
                if rate != 16000 or pcm.shape[1] != 1 or not len(pcm) or not normalize(original):
                    raise ValueError("expected nonempty 16 kHz mono speech and transcript")
                rows.append({"audio_path": str(audio.relative_to(root)), "text": normalize(original),
                             "text_original": original, "language": "en", "source": "librispeech",
                             "subset": subset, "source_id": identity, "speaker_id": "ls:" + identity.split("-")[0],
                             "duration_seconds": info.duration, "sample_rate": rate,
                             "sha256": digest(audio), "pcm_sha256": hashlib.sha256(pcm.tobytes()).hexdigest()})
            except Exception as error:
                rejected.append({"source_id": identity, "reason": str(error)})
    if not rows:
        raise ValueError(f"no valid recordings in {subset}")
    return rows, rejected


def check_splits(splits):
    audio_owners, speaker_owners, text_owners = {}, {}, {}
    duplicate_texts = Counter()
    for split, rows in splits.items():
        for row in rows:
            for key, owners in [("pcm_sha256", audio_owners), ("speaker_id", speaker_owners)]:
                value = row.get(key)
                if value and value in owners and owners[value] != split:
                    raise ValueError(f"{key} overlap between {owners[value]} and {split}")
                if value:
                    owners[value] = split
            text = normalize(row["text"])
            if text in text_owners and text_owners[text] != split:
                duplicate_texts[f"{text_owners[text]}/{split}"] += 1
            text_owners.setdefault(text, split)
    return dict(duplicate_texts)


def prepare(job, progress):
    config = job["training_config"]
    root = Path(job["output_root"]).resolve()
    os.environ.setdefault("HF_HOME", str(root / "hub-cache"))
    os.environ.setdefault("HF_XET_HIGH_PERFORMANCE", "1")
    recipe = config["dataset_recipe"]
    root.mkdir(parents=True, exist_ok=True)
    if (root / "dataset-version.json").exists():
        publish_archive(job, progress)
        return
    if recipe.get("type") == "subset":
        from dataset_subset import prepare as prepare_subset
        prepare_subset(job, progress)
        return
    if recipe.get("type") == "text":
        from text_dataset import prepare as prepare_text
        prepare_text(job, progress)
        return
    if recipe.get("type") == "mixture":
        from speech_mixture import prepare_mixture
        prepare_mixture(job, progress)
        return
    if recipe.get("type") == "hub_speech":
        from speech_hub import prepare_hub
        prepare_hub(job, progress)
        return
    if recipe.get("type") == "fleurs":
        prepare_fleurs(job, progress)
        return
    if shutil.disk_usage(root).free < int(config.get("min_free_disk_bytes", 200 * 1024 ** 3)):
        raise ValueError("insufficient storage capacity for speech preparation")
    progress.emit("events", phase="downloading", message="Downloading speech archives on the storage node")
    entries = recipe.get("archives", [])
    def acquire(entry):
        path = root / "archives" / (entry["name"] + ".tar.gz")
        download(entry["url"], path, entry["md5"], progress.should_stop)
        progress.emit("events", phase="extracting", archive=entry["name"], bytes=path.stat().st_size)
        extract(path, root / "sources" / entry["name"], entry.get("text_only", False))
        return {**entry, "sha256": digest(path), "size_bytes": path.stat().st_size}
    with concurrent.futures.ThreadPoolExecutor(max_workers=int(config.get("download_workers", 3))) as pool:
        sources = list(pool.map(acquire, entries))
    speech_entries = [entry for entry in entries if not entry.get("text_only")]
    if recipe.get("huggingface_source"):
        speech_entries, hub_source = acquire_librispeech_hub(root, recipe["huggingface_source"], progress)
        sources.append(hub_source)
    if recipe.get("punctuation_hub_source"):
        sources.append(acquire_punctuation_text(root, recipe["punctuation_hub_source"], progress))
    progress.emit("events", phase="validating", message="Checking decoded audio and split boundaries")
    splits = {"train": [], "validation": [], "test": []}
    rejects = []
    for entry in speech_entries:
        rows, rejected = scan_librispeech(root, entry["name"], progress)
        splits[entry["split"]].extend(rows)
        rejects.extend(rejected)
        progress.emit("events", phase="validating", subset=entry["name"],
                      recordings=len(rows), rejected_recordings=len(rejected))
    text_overlap = check_splits(splits)
    # Preserve official test sets. Remove repeated evaluation transcripts from train only.
    evaluation_text = {normalize(row["text"]) for split in ["validation", "test"] for row in splits[split]}
    before = len(splits["train"])
    splits["train"] = [row for row in splits["train"] if normalize(row["text"]) not in evaluation_text]
    for split, rows in splits.items():
        write_rows(root / (split + ".jsonl"), rows)
    for subset in ["train-clean-100", "train-clean-360", "train-other-500"]:
        write_rows(root / (subset + ".jsonl"), [row for row in splits["train"] if row["subset"] == subset])
    words = build_words(splits["train"], int(recipe.get("word_vocab_size", 229457)))
    atomic_json(root / "words.json", words)
    vocabulary = set(words)
    summary = {}
    for split, rows in splits.items():
        tokens = Counter(word for row in rows for word in normalize(row["text"]).split())
        summary[split] = {"rows": len(rows), "hours": sum(row["duration_seconds"] for row in rows) / 3600,
                          "speakers": len({row["speaker_id"] for row in rows}),
                          "oov_rate": sum(count for word, count in tokens.items() if word not in vocabulary) / max(1, tokens.total())}
    punct = []
    for original in sorted((root / "sources").rglob("*.original.txt")):
        text = original.read_text(encoding="utf-8").strip()
        if not text or normalize(text) in evaluation_text:
            continue
        # LibriTTS train-clean-100 uses the same train speakers as LibriSpeech.
        punct.append({"text_original": text, "text": normalize(text), "language": "en",
                      "source_id": original.stem, "speaker_id": original.parent.parent.name})
    write_rows(root / "punctuation.jsonl", punct)
    quality = {"valid": not rejects, "splits": summary, "rejected": rejects,
               "cross_split_text_matches": text_overlap, "training_text_duplicates_removed": before - len(splits["train"]),
               "word_count": len(words), "punctuation_rows": len(punct)}
    atomic_json(root / "quality.json", quality)
    atomic_json(root / "sources.json", {"archives": sources, "word_list": {"library": "wordfreq==3.1.1",
                "data_license": "CC-BY-SA-4.0", "attribution": "Robyn Speer and wordfreq data contributors",
                "source": "https://github.com/rspeer/wordfreq", "training_words_included": True}})
    retain_wordfreq_licences(root)
    if rejects:
        raise ValueError("audio validation failed; inspect quality.json before publishing")
    files = []
    for path in sorted(root.rglob("*")):
        relative = path.relative_to(root)
        retained = {"sources", "audio", "licenses", "words.json", "quality.json", "sources.json", "train.jsonl",
                    "validation.jsonl", "test.jsonl", "punctuation.jsonl", "train-clean-100.jsonl",
                    "train-clean-360.jsonl", "train-other-500.jsonl"}
        if not path.is_file() or relative.parts[0] not in retained:
            continue
        files.append({"path": str(relative), "size_bytes": path.stat().st_size, "sha256": digest(path)})
    manifest = {"format": "naim-speech-dataset-v1", "storage_node_name": job["node_name"],
                "version": recipe["version"], "files": files, "quality": quality}
    atomic_json(root / "dataset-version.json", manifest)
    publish_archive(job, progress)


def publish_archive(job, progress):
    root = Path(job["output_root"])
    manifest = json.loads((root / "dataset-version.json").read_text())
    if not manifest["quality"]["valid"] or manifest["version"] != job["training_config"]["dataset_recipe"]["version"]:
        raise ValueError("the published dataset version does not match this preparation job")
    verify_speech_records(root, manifest, progress)
    if (root / "dataset-artifact.json").exists():
        reference = json.loads((root / "dataset-artifact.json").read_text())
        if digest(reference["archive_path"]) != reference["archive_sha256"]:
            raise ValueError("the published transfer archive has changed")
        progress.report("completed", artifact_type="text_dataset" if manifest["format"] == "naim-text-dataset-v1" else "speech_dataset", dataset_path=str(root),
                        dataset_artifact=reference, inspection=manifest["quality"], dataset_sources=manifest.get("sources", []))
        return
    progress.emit("events", phase="packaging", message="Publishing the verified transfer archive")
    archive = root / "package" / "dataset.tar"
    archive.parent.mkdir(exist_ok=True)
    with tarfile.open(archive.with_suffix(".tar.partial"), "w") as writer:
        for item in manifest["files"]:
            writer.add(root / item["path"], arcname=item["path"], recursive=False)
        writer.add(root / "dataset-version.json", arcname="dataset-version.json", recursive=False)
    archive.with_suffix(".tar.partial").replace(archive)
    reference = {"storage_node_name": job["node_name"], "version": manifest["version"],
                 "archive_path": str(archive), "archive_sha256": digest(archive),
                 "manifest_sha256": digest(root / "dataset-version.json")}
    atomic_json(root / "dataset-artifact.json", reference)
    progress.report("completed", artifact_type="text_dataset" if manifest["format"] == "naim-text-dataset-v1" else "speech_dataset", dataset_path=str(root),
                    dataset_artifact=reference, inspection=manifest["quality"], dataset_sources=manifest.get("sources", []))


def prepare_fleurs(job, progress):
    import io
    import numpy as np
    import soundfile as sf
    from datasets import Audio, load_dataset
    from huggingface_hub import HfApi
    root = Path(job["output_root"])
    recipe = job["training_config"]["dataset_recipe"]
    revision = recipe.get("revision") or HfApi().dataset_info("google/fleurs").sha
    splits, summary = {}, {}
    for split in ["train", "validation", "test"]:
        data = load_dataset("google/fleurs", "en_us", revision=revision,
                            split=split, cache_dir=str(root / "download-cache")).cast_column("audio", Audio(decode=False))
        rows = []
        for index, item in enumerate(data):
            if progress.should_stop():
                raise InterruptedError("FLEURS preparation stopped")
            encoded = item["audio"]
            pcm, rate = read_normalized_audio(io.BytesIO(encoded["bytes"]) if encoded.get("bytes") else encoded["path"])
            if rate != 16000 or pcm.shape[1] != 1 or not len(pcm) or not normalize(item["transcription"]):
                raise ValueError("invalid FLEURS audio or transcript")
            relative = Path("audio") / split / f"{index:06d}.wav"
            path = root / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            sf.write(path, pcm, rate, format="WAV", subtype="FLOAT")
            restored, restored_rate = read_normalized_audio(path)
            if restored_rate != rate or not np.array_equal(pcm, restored):
                raise ValueError("prepared audio differs from its normalized source waveform")
            rows.append({"audio_path": str(relative), "text": normalize(item["transcription"]),
                         "text_original": item.get("raw_transcription", item["transcription"]), "language": "en",
                         "source": "fleurs", "subset": "fleurs-" + split, "source_id": str(item["id"]),
                         "duration_seconds": len(pcm) / rate, "sample_rate": rate,
                         "sha256": digest(path), "pcm_sha256": hashlib.sha256(pcm.tobytes()).hexdigest()})
        splits[split] = rows
    held_out_audio = {row["pcm_sha256"] for split in ["validation", "test"] for row in splits[split]}
    removed = [row["source_id"] for row in splits["train"] if row["pcm_sha256"] in held_out_audio]
    splits["train"] = [row for row in splits["train"] if row["pcm_sha256"] not in held_out_audio]
    overlap = check_splits({"train": splits["train"], "evaluation": splits["validation"] + splits["test"]})
    validation_audio = {row["pcm_sha256"] for row in splits["validation"]}
    held_out_overlap = sum(row["pcm_sha256"] in validation_audio for row in splits["test"])
    evaluation_text = {row["text"] for split in ["validation", "test"] for row in splits[split]}
    splits["train"] = [row for row in splits["train"] if row["text"] not in evaluation_text]
    for split, rows in splits.items():
        write_rows(root / (split + ".jsonl"), rows)
        summary[split] = {"rows": len(rows), "hours": sum(row["duration_seconds"] for row in rows) / 3600,
                          "speakers": None, "speaker_identity": "not supplied", "oov_rate": None}
    quality = {"valid": True, "splits": summary, "cross_split_text_matches": overlap,
               "training_audio_overlap_removed": removed, "validation_test_audio_matches": held_out_overlap,
               "official_evaluation_sets_preserved": True}
    atomic_json(root / "quality.json", quality)
    atomic_json(root / "sources.json", {"dataset": "google/fleurs", "revision": revision,
                "config": "en_us", "license": "CC-BY-4.0", "source": "https://huggingface.co/datasets/google/fleurs"})
    files = [{"path": str(path.relative_to(root)), "size_bytes": path.stat().st_size, "sha256": digest(path)}
             for path in sorted(root.rglob("*")) if path.is_file() and
             path.relative_to(root).parts[0] in {"audio", "train.jsonl", "validation.jsonl", "test.jsonl", "quality.json", "sources.json"}]
    atomic_json(root / "dataset-version.json", {"format": "naim-speech-dataset-v1", "storage_node_name": job["node_name"],
                "version": recipe["version"], "files": files, "quality": quality})
    publish_archive(job, progress)


def acquire_librispeech_hub(root, source, progress):
    from datasets import Audio, load_dataset
    revision = source["revision"]
    progress.emit("events", phase="downloading", message="Downloading the OpenSLR Hugging Face snapshot", revision=revision)
    data = load_dataset(source["repo_id"], source.get("config", "all"), revision=revision,
                        cache_dir=str(root / "download-cache"))
    entries = []
    split_map = {"train.clean.100": ("train-clean-100", "train"), "train.clean.360": ("train-clean-360", "train"),
                 "train.other.500": ("train-other-500", "train"), "validation.clean": ("dev-clean", "validation"),
                 "validation.other": ("dev-other", "validation"), "test.clean": ("test-clean", "test"),
                 "test.other": ("test-other", "test")}
    for split, (subset, destination_split) in split_map.items():
        texts = {}
        for item in data[split].cast_column("audio", Audio(decode=False)):
            if progress.should_stop():
                raise InterruptedError("LibriSpeech preparation stopped")
            identity = item["id"]
            speaker, chapter, _ = identity.split("-")
            if not all(part.isdigit() for part in identity.split("-")):
                raise ValueError("unsafe speech source identifier")
            directory = root / "sources" / subset / "LibriSpeech" / subset / speaker / chapter
            directory.mkdir(parents=True, exist_ok=True)
            audio = item["audio"]
            target = directory / (identity + ".flac")
            if audio.get("bytes"):
                target.write_bytes(audio["bytes"])
            else:
                shutil.copyfile(audio["path"], target)
            texts.setdefault(directory, []).append(identity + " " + item["text"])
        for directory, lines in texts.items():
            (directory / (directory.parent.name + "-" + directory.name + ".trans.txt")).write_text("\n".join(lines) + "\n")
        entries.append({"name": subset, "split": destination_split})
    return entries, {**source, "license": "CC-BY-4.0", "source": "https://huggingface.co/datasets/openslr/librispeech_asr",
                     "format": "Parquet mirror of the original LibriSpeech recordings and official splits"}


def acquire_punctuation_text(root, source, progress):
    import pyarrow.parquet as pq
    from huggingface_hub import HfApi, HfFileSystem
    repository, revision = source["repo_id"], source["revision"]
    info = HfApi().dataset_info(repository, revision=revision)
    fs = HfFileSystem()
    count = 0
    for entry in info.siblings:
        if not entry.rfilename.startswith("data/train.clean.100/") or not entry.rfilename.endswith(".parquet"):
            continue
        if progress.should_stop():
            raise InterruptedError("punctuation text preparation stopped")
        # Parquet range reads fetch text columns without downloading audio columns.
        with fs.open(f"datasets/{repository}@{revision}/{entry.rfilename}", "rb", block_size=1024 * 1024) as reader:
            table = pq.read_table(reader, columns=["text_original", "speaker_id", "id"])
        for row in table.to_pylist():
            speaker = str(row["speaker_id"])
            identifier = str(row["id"])
            if not speaker.isdigit() or not all(ch.isalnum() or ch in "-_" for ch in identifier):
                raise ValueError("unsafe punctuation source identifier")
            path = root / "sources" / "libritts-text" / speaker / "chapter" / (identifier + ".original.txt")
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(row["text_original"], encoding="utf-8")
            count += 1
    if not count:
        raise ValueError("punctuation source has no training text")
    progress.emit("events", phase="punctuation-text-ready", rows=count)
    return {**source, "rows": count, "license": "CC-BY-4.0", "original_source": "https://www.openslr.org/60/"}


def materialize(job, progress=None):
    import fcntl
    config = job.get("training_config", {})
    if not config.get("dataset_artifact"):
        return
    root = Path(config["dataset_root"])
    root.mkdir(parents=True, exist_ok=True)
    lock_path = root / "materialize.lock"
    with lock_path.open("r" if lock_path.exists() else "a+") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        _materialize(job, progress)


def _materialize(job, progress=None):
    config = job.get("training_config", {})
    reference = config.get("dataset_artifact")
    if not reference:
        return
    if progress:
        progress.emit("events", phase="verifying-dataset", message="Checking the selected dataset archive and files")
    root = Path(config["dataset_root"]).resolve()
    archive = root / "dataset.tar"
    stamp = Path(job["output_root"]) / "verified-input.json"
    attempt = {"job_id": job["job_id"], "assignment_id": job.get("assignment_id"), "reference": reference}
    from input_verification import verify_files
    target = root / "prepared"
    marker = target / "dataset-version.json"
    if not marker.exists():
        if digest(archive, progress=progress) != reference["archive_sha256"]:
            raise ValueError("dataset transfer archive checksum mismatch")
        staging = root / "prepared.partial"
        staging.mkdir(exist_ok=True)
        with tarfile.open(archive, "r:") as source:
            for member in source:
                path = Path(member.name)
                if path.is_absolute() or ".." in path.parts or not member.isfile():
                    raise ValueError("unsafe dataset archive entry")
                destination = staging / path
                destination.parent.mkdir(parents=True, exist_ok=True)
                with source.extractfile(member) as reader, destination.open("wb") as writer:
                    shutil.copyfileobj(reader, writer)
        if digest(staging / "dataset-version.json", progress=progress) != reference["manifest_sha256"]:
            raise ValueError("dataset version checksum mismatch")
        staging.replace(target)
    if digest(marker, progress=progress) != reference["manifest_sha256"]:
        raise ValueError("cached dataset version differs from the job input")
    manifest = json.loads(marker.read_text())
    if manifest["version"] != reference["version"] or not manifest["quality"]["valid"]:
        raise ValueError("dataset version is invalid or does not match")
    verify_files(target, manifest["files"], reference["manifest_sha256"], progress)
    verify_speech_records(target, manifest, progress)
    atomic_json(stamp, attempt)
    # Runtime paths are derived from the verified version, never from a storage host's path.
    source_name = Path(job["dataset_source"]).name
    job["dataset_source"] = str(target / source_name)
    config["dataset_root"] = str(target)
    for key in ["validation_source", "test_source", "word_vocabulary_source", "punctuation_source"]:
        if config.get(key) and not Path(config[key]).is_absolute():
            config[key] = str(target / Path(config[key]).name)
    from speech_mixture import validate_mixture_sources
    validate_mixture_sources(job, progress)


def build_words(rows, size):
    from wordfreq import iter_wordlist
    training = Counter(word for row in rows for word in normalize(row["text"]).split())
    words = ["<unk>"] + [word for word, _ in training.most_common()]
    seen = set(words)
    for candidate in iter_wordlist("en", wordlist="large"):
        word = normalize(candidate)
        if word and " " not in word and word not in seen:
            words.append(word)
            seen.add(word)
        if len(words) >= size:
            break
    if len(words) < size:
        raise ValueError("the selected independent vocabulary is too small")
    return words


def retain_wordfreq_licences(root):
    from importlib.metadata import distribution
    package = distribution("wordfreq")
    target = root / "licenses" / "wordfreq"
    target.mkdir(parents=True, exist_ok=True)
    for entry in package.files:
        if Path(entry).name.lower().startswith("license"):
            shutil.copyfile(package.locate_file(entry), target / Path(entry).name)
    (target / "README.txt").write_text(package.metadata.get_payload(), encoding="utf-8")

"""File operations for the universal Training graph. No model policy is selected here."""
import hashlib
import json
from pathlib import Path
import shutil
from urllib.parse import urlparse

from artifact_transfer import materialize, safe_relative, verify
from executor_sdk import artifact, artifact_manifest, checksum, emit, request, result, stopped
from progress import atomic_json


def check_stop():
    if stopped():
        raise InterruptedError("file operation stopped")


def copy_tree(source, target):
    source = Path(source).resolve(strict=True)
    target = Path(target)
    if target.resolve().is_relative_to(source):
        raise ValueError("select a concrete input outside this operation's output directory")
    files = [source] if source.is_file() else sorted(path for path in source.rglob("*") if path.is_file())
    target.mkdir(parents=True)
    for index, path in enumerate(files, 1):
        check_stop()
        if path.is_symlink() or (source.is_dir() and not path.resolve().is_relative_to(source)):
            raise ValueError("source files must stay within the selected directory")
        destination = target / (path.name if source.is_file() else path.relative_to(source))
        destination.parent.mkdir(parents=True, exist_ok=True)
        before = checksum(path)
        shutil.copyfile(path, destination)
        if checksum(destination) != before or checksum(path) != before:
            raise ValueError("source file changed during import")
        emit("metrics", phase="importing-files", prepared_files=index, total_files=len(files))


def fetch(value, root, kind):
    import fsspec
    from source_credentials import load as source_credentials
    params = value["parameters"]
    profile = source_credentials(params)
    source = params["source"]
    target = root / "source"
    provenance = {"source": source, "source_type": params["source_type"], "configuration": params.get("configuration", ""), "credential_profile": params.get("credential_profile", "")}
    if params["source_type"] == "storage":
        copy_tree(source, target)
    elif params["source_type"] == "huggingface":
        from huggingface_hub import HfApi, snapshot_download
        repo_type = "model" if kind == "model" else "dataset"
        token = profile["credentials"]["token"] if profile else None
        api = HfApi(token=token)
        info = api.repo_info(source, repo_type=repo_type, revision=params.get("revision") or "main")
        provenance["revision"] = info.sha
        snapshot_download(source, repo_type=repo_type, revision=info.sha, local_dir=target,
                          allow_patterns=params.get("include_patterns") or None, token=token)
        # Hub download receipts contain local timestamps, not repository data.
        # Exclude them from the immutable artifact identity after completion.
        receipts = target / ".cache/huggingface"
        if receipts.exists(): shutil.rmtree(receipts)
    else:
        parsed = urlparse(source)
        if parsed.username or parsed.password:
            raise ValueError("use a configured storage credential instead of a password in the URL")
        if params["source_type"] == "http" and parsed.scheme not in {"http", "https"}:
            raise ValueError("use an HTTP or HTTPS source URL")
        if params["source_type"] == "s3" and parsed.scheme != "s3":
            raise ValueError("use an s3://bucket/key source")
        options = {"anon": profile is None} if params["source_type"] == "s3" else {}
        endpoint = (profile["endpoint_url"] if profile else params.get("endpoint_url")) if params["source_type"] == "s3" else None
        if profile:
            credentials = profile["credentials"]
            options.update(key=credentials["access_key_id"], secret=credentials["secret_access_key"])
            if credentials.get("session_token"): options["token"] = credentials["session_token"]
        if endpoint:
            options["client_kwargs"] = {"endpoint_url": endpoint}
        fs, path = fsspec.core.url_to_fs(source, **options)
        files = sorted(fs.find(path)) if fs.isdir(path) else [path]
        target.mkdir()
        for index, remote in enumerate(files, 1):
            check_stop()
            relative = Path(remote).relative_to(path) if len(files) > 1 or fs.isdir(path) else Path(remote).name
            destination = target / safe_relative(relative)
            destination.parent.mkdir(parents=True, exist_ok=True)
            partial = destination.with_suffix(destination.suffix + ".part")
            offset = partial.stat().st_size if partial.exists() else 0
            with fs.open(remote, "rb") as reader, partial.open("ab") as writer:
                reader.seek(offset)
                while True:
                    check_stop()
                    block = reader.read(8 * 1024 * 1024)
                    if not block: break
                    writer.write(block)
                    emit("metrics", phase="downloading", download_bytes=writer.tell(), source_file=index, total_files=len(files))
            partial.replace(destination)
    output = artifact(kind, target, provenance=provenance)
    result({"output": output})


def verify_inputs(value):
    from executors.framework_support import FrameworkProgress
    sources = value["inputs"]["artifacts"]
    if not isinstance(sources, list) or not sources:
        raise ValueError("connect at least one model input before preparation")
    progress, checked = FrameworkProgress(value), set()
    for source in sources:
        verify(source, progress, checked=checked)
    identities = sorted({source["sha256"] for source in sources})
    result({"report": {"kind": "report", "complete": True, "passed": True,
                       "artifact_ids": identities, "artifact_count": len(identities)}})


def inspect(value):
    source = artifact_manifest(value["inputs"]["artifact"])
    verify(source)
    root = Path(source["path"])
    files = source["files"]
    examples = []
    for entry in files:
        path = root / entry["path"] if root.is_dir() else root
        if path.suffix.lower() in {".jsonl", ".ndjson"}:
            with path.open(encoding="utf-8") as stream:
                for line in stream:
                    if len(examples) >= 5: break
                    if line.strip(): examples.append(json.loads(line))
            break
    result({"report": {"kind": "report", "artifact_id": source["sha256"], "file_count": len(files),
                        "size_bytes": sum(entry["size_bytes"] for entry in files),
                        "columns": list(examples[0]) if examples and isinstance(examples[0], dict) else [], "examples": examples}})


def prepare(value, root):
    from datasets import DatasetDict, load_dataset
    from dataset_preparation import write_prepared
    params = value["parameters"]
    source = value["inputs"]["dataset"]
    verify(source)
    source_root = Path(source["path"])
    data_format = params["format"]
    configuration = source.get("provenance", {}).get("configuration") or None
    kwargs = {"cache_dir": str(root / "loader-cache")}
    if source.get("format") in {"naim-speech-dataset-v1", "naim-text-dataset-v1"}:
        # These packages also contain version and vocabulary JSON files. Load
        # only the declared record splits, never those auxiliary files.
        rows = load_dataset("json", data_files={split: str(source_root / safe_relative(split + ".jsonl"))
                            for split, count in source["splits"].items() if count}, **kwargs)
    else:
        from datasets.data_files import DataFilesDict, get_data_patterns
        extensions = {"json": [".json", ".jsonl", ".ndjson"],
                      "csv": [".csv", ".tsv"], "parquet": [".parquet"]}
        patterns = params.get("record_files") or None
        if patterns:
            if not isinstance(patterns, dict) or any(
                    not isinstance(paths, list) or not paths or
                    any(not isinstance(path, str) or not path for path in paths)
                    for paths in patterns.values()):
                raise ValueError("Select a non-empty list of record file patterns for each source split.")
            patterns = {split: [str(safe_relative(path)) for path in paths]
                        for split, paths in patterns.items()}
        elif data_format in extensions:
            patterns = get_data_patterns(str(source_root))
        if patterns:
            kwargs["data_files"] = DataFilesDict.from_patterns(
                patterns, base_path=str(source_root),
                allowed_extensions=extensions.get(data_format))
        if data_format == "auto":
            rows = load_dataset(str(source_root), name=configuration, **kwargs)
        else:
            rows = load_dataset(data_format, data_dir=str(source_root), **kwargs)
    # Raw media stays encoded until the selected model executor prepares it.
    for split, dataset in rows.items():
        for name, feature in dataset.features.items():
            if hasattr(feature, "decode"):
                import copy
                encoded = copy.copy(feature)
                encoded.decode = False
                rows[split] = rows[split].cast_column(name, encoded)
    names = params.get("split_mapping") or {"train": "train", "validation": "validation", "test": "test"}
    selected = {key: rows[name] for key, name in names.items() if name in rows}
    if "train" not in selected: raise ValueError("select an existing training split")
    limits = params.get("row_limits", {})
    if not isinstance(limits, dict) or any(
            key not in selected or isinstance(limit, bool) or not isinstance(limit, int) or limit < 1
            for key, limit in limits.items()):
        raise ValueError("Use positive sample limits for existing mapped source splits.")
    source_counts = {key: len(dataset) for key, dataset in selected.items()}
    selected = {key: dataset.select(range(min(len(dataset), limits[key]))) if key in limits else dataset
                for key, dataset in selected.items()}
    metadata = write_prepared(selected, params, root / "prepared", source_root,
                              lambda split, count: emit("metrics", phase="preparing-dataset", split=split, prepared_rows=count))
    metadata["source_artifact_id"] = source["sha256"]
    metadata["source_splits"] = names
    if limits:
        metadata["source_sampling"] = {"policy": "first_records_per_source_split",
            "limits": limits, "source_counts": source_counts,
            "selected_counts": {key: len(dataset) for key, dataset in selected.items()}}
    atomic_json(root / "prepared/dataset.json", metadata)
    result({"dataset": artifact("dataset", root / "prepared", format="naim-records-v1", splits=metadata["splits"],
                                 columns=list(metadata["field_mapping"]), provenance=metadata),
            "report": {"kind": "report", "valid": True, **metadata}})


def main():
    value = request()
    root = Path(value["output_root"])
    operation = value["operation"]
    if operation in {"fetch_dataset", "fetch_model"}:
        fetch(value, root, "model" if operation == "fetch_model" else "dataset")
    elif operation == "materialize":
        from executors.framework_support import FrameworkProgress
        result({"output": materialize(value["inputs"]["artifact"], root / "materialized", FrameworkProgress(value))})
    elif operation == "verify_inputs":
        verify_inputs(value)
    elif operation == "inspect":
        inspect(value)
    elif operation == "prepare":
        prepare(value, root)
    elif operation == "speech_dataset":
        from executors.speech_data import convert
        import os
        result({"dataset": convert({**value, "node_name": os.environ.get("NAIM_EXECUTOR_NODE", "")}, root)})
    elif operation == "restore_package":
        from archive_import import restore
        result({"output": restore(value["parameters"], root)})
    elif operation == "adopt_native":
        from native_artifact import adopt
        result({"output": adopt(value)})
    elif operation == "unpack":
        from source_archive import unpack
        result({"dataset": unpack(value, root)})
    else:
        raise ValueError("unsupported core file operation")


if __name__ == "__main__":
    main()

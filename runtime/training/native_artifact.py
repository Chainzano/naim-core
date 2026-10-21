"""Measure a worker-prepared native view and bind its checked dependencies."""
import json
from pathlib import Path

from artifact_transfer import safe_relative, verify
from executor_sdk import artifact, checksum, stopped
from executors.framework_support import FrameworkProgress
from input_verification import verify_files


def row_count(summary):
    if isinstance(summary, int) and not isinstance(summary, bool) and summary >= 0:
        return summary
    if not isinstance(summary, dict):
        raise ValueError("native split counts must be nonnegative integers")
    if "rows" in summary:
        return row_count(summary["rows"])
    return sum(row_count(value) for value in summary.values())


def adopt(value):
    selected = value.get("native_source")
    if not isinstance(selected, dict):
        raise ValueError("select a completed native source through the controller")
    root = Path(selected["path"])
    marker = root / safe_relative(selected["marker"])
    if checksum(marker) != selected["manifest_sha256"]:
        raise ValueError("the prepared native source manifest changed")
    document = json.loads(marker.read_text())
    progress = FrameworkProgress(value)
    inputs = value["inputs"].get("sources", [])
    if not isinstance(inputs, list):
        raise ValueError("connect native source dependencies as an artifact list")
    for item in inputs:
        verify(item, progress)
        if item["kind"] != "dataset":
            raise ValueError("native source dependencies must be checked datasets")
    references, bindings = [], {}

    def bind(key, item):
        references.append({"key": key, "kind": item["kind"], "format": item["format"], "sha256": item["sha256"]})
        bindings[key] = item

    metadata = {"native_manifest_sha256": selected["manifest_sha256"]}
    if selected["kind"] == "cache":
        if not document.get("complete") or len(inputs) != 1:
            raise ValueError("connect one checked target dataset to a complete native cache")
        bind("dataset", inputs[0])
        metadata.update(dataset_id=inputs[0]["sha256"], compatibility={key: document[key] for key in
            ["encoder_sha256", "base_config_sha256", "audio_feature_layer", "vocabulary_sha256"]})
    elif selected["kind"] == "dataset":
        if document.get("format") != selected["format"] or not document.get("quality", {}).get("valid"):
            raise ValueError("select a complete native dataset of the declared format")
        native_sources = document.get("sources", [])
        if native_sources:
            by_marker = {}
            for item in inputs:
                identity = item.get("native_manifest_sha256")
                if identity in by_marker and by_marker[identity]["sha256"] != item["sha256"]:
                    raise ValueError("choose one checked content version per native source")
                by_marker[identity] = item
            expected = {source["dataset_artifact"]["manifest_sha256"] for source in native_sources}
            if set(by_marker) != expected:
                raise ValueError("connect every native mixture source with its original manifest")
            for source in native_sources:
                bind(source["name"], by_marker[source["dataset_artifact"]["manifest_sha256"]])
        elif inputs:
            raise ValueError("this native dataset has no source dependencies")
        columns = ["text"] if selected["format"] == "naim-text-dataset-v1" else ["audio_path", "text", "language"]
        splits = {}
        for split, summary in document["quality"]["splits"].items():
            relative = safe_relative(split + ".jsonl")
            if len(relative.parts) != 1:
                raise ValueError("native split names must stay inside their dataset")
            count = 0
            with (root / relative).open(encoding="utf-8") as reader:
                for line in reader:
                    if stopped(): raise InterruptedError("native adoption stopped")
                    if not line.strip(): continue
                    row = json.loads(line)
                    if any(not isinstance(row.get(key), str) or not row[key] for key in columns):
                        raise ValueError("native dataset records are missing required fields")
                    audio_root = root
                    if native_sources:
                        name = row.get("dataset_source_name")
                        if name not in bindings: raise ValueError("a native record has an unknown source")
                        audio_root = Path(bindings[name]["path"])
                    if "audio_path" in columns and not (audio_root / safe_relative(row["audio_path"])).is_file():
                        raise ValueError("a native dataset recording is missing")
                    count += 1
            if count != row_count(summary):
                raise ValueError("native split counts differ from the checked version")
            splits[split] = count
        metadata.update(columns=columns, splits=splits)
    else:
        raise ValueError("this native source format has no registered importer")
    verify_files(root, document["files"], selected["manifest_sha256"], progress)
    from speech_dataset import verify_speech_records
    verify_speech_records(root, document, progress)
    result = artifact(selected["kind"], root, format=selected["format"], dependencies=references,
                      allow_stop=True, **metadata)
    if bindings: result["dependency_bindings"] = bindings
    return result

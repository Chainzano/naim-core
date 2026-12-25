"""Build the file-operation manifest for an immutable Training image."""
from copy import deepcopy


def field(title, description, kind="string", **values):
    return {"type": kind, "title": title, "description": description, **values}


def port(key, kind, label, description, **values):
    return {"key": key, "type": kind, "label": label, "description": description, **values}


def operation(name, label, description, inputs, outputs, properties=None, required=None, category="prepare", gpu=False, entrypoint=None):
    disk = {"temporary_bytes": 1024 ** 3, "input_multiplier": 1 if category == "prepare" else 0,
            "model_multiplier": 1 if category in {"train", "calibrate", "export"} else 0,
            "checkpoint_copies": 2 if category == "train" else 0, "complete": False}
    return {"id": name, "label": label, "description": description,
            "entrypoint": entrypoint or ["python3", "-m", "executors.core"],
            "inputs": inputs, "outputs": outputs,
            "parameters": {"type": "object", "properties": properties or {}, "required": required or [], "additionalProperties": False},
            "resources": {"gpu": gpu, **({"training_group": True} if gpu and category == "train" else {}),
                           "min_gpu_memory_mb": 1024 if gpu else 0, "min_host_memory_mb": 1024, "min_disk_mb": 1024, "disk_usage": disk},
            "category": category}


def build(image):
    sources = {
        "source_type": field("Source type", "Where NAIM obtains the original files.", enum=["storage", "huggingface", "http", "s3"], default="storage"),
        "source": field("Source", "Select a storage file or directory, a repository, an HTTP URL or an s3:// location.", minLength=1),
        "revision": field("Source revision", "Hugging Face revision. NAIM resolves it to an immutable commit and records that commit.", default="main"),
        "configuration": field("Dataset configuration", "Dataset configuration used by the source, if it has several configurations.", default=""),
        "include_patterns": field("File patterns", "Optional repository file patterns. An empty list downloads the complete source.", "array", items={"type": "string"}, default=[]),
        "credential_profile": field("Source credential profile", "An administrator profile sealed for this node and source. Leave empty for a public source.", default=""),
        "endpoint_url": field("S3 endpoint", "Custom S3-compatible endpoint. Leave empty for the standard service.", default=""),
    }
    ops = []
    for name, kind, label in [("fetch_dataset", "dataset", "Get source dataset"), ("fetch_model", "model", "Get base model")]:
        ops.append(operation(name, label, "Acquire versioned files on the selected storage node.", [],
                             [port("output", kind, label, "Checked source files and their origin.")], sources, ["source_type", "source"], "source"))
    for item in ops:
        item["mounts"] = [{"parameter": "source", "when": {"source_type": "storage"}}]
        item["source_credentials"] = "node-sealed-file-v1"
    restore = operation("restore_package", "Import a saved package", "Check an existing storage archive and restore a versioned dataset or model. Import does not accept a model for automatic use.", [],
        [port("output", "artifact", "Imported version", "Checked files with their original package identity.")], {
            "archive_path": field("Storage package", "The archive retained on the registered source storage node.", minLength=1),
            "archive_sha256": field("Package checksum", "The recorded SHA-256 of the complete archive.", pattern="^[a-f0-9]{64}$"),
            "member_root": field("Directory in package", "Import this directory. Empty imports the complete archive.", default=""),
            "artifact_kind": field("Package type", "Select the input type produced by this package.", enum=["model", "dataset"]),
            "artifact_format": field("Package format", "The registered format required by the next operation.", minLength=1),
            "family": field("Model family", "The model task family, if the package contains a model.", default=""),
            "dataset_manifest_sha256": field("Dataset version checksum", "For a native dataset, check its recorded dataset-version.json before reading records.", pattern="^$|^[a-f0-9]{64}$", default=""),
            "source_job_id": field("Original result", "The completed result that published this package.", default=""),
        }, ["archive_path", "archive_sha256", "artifact_kind", "artifact_format"], "source")
    restore["mounts"] = [{"parameter": "archive_path"}]
    restore["resources"]["min_host_memory_mb"] = 2048
    ops.append(restore)
    adopt = operation("adopt_native", "Import native files without a copy", "Check files from a completed native result. The worker creates hard links inside this action. No archive or payload copy is made.",
        [port("sources", "dataset", "Native source dependencies", "For a mixture, connect all original source datasets. For a feature cache, connect its target dataset. A leaf dataset needs no source connection.", multiple=True, required=False)],
        [port("output", "artifact", "Checked native version", "A versioned dataset or cache with measured files and typed source references.")], {
            "candidate": field("Completed native source", "Select a recorded copy on the execution node. Arbitrary host paths are not accepted.", **{"x-naim-resource": {"collection": "native_sources", "match_parameter": {"node_name": "node_name"}}}),
        }, ["candidate"], "source")
    adopt["native_source_parameter"] = "candidate"
    ops.append(adopt)
    ops.append(operation("materialize", "Prepare artifact on node", "Transfer and verify an artifact before model computation.",
                         [port("artifact", "artifact", "Artifact", "A versioned model, dataset or cache.")],
                         [port("output", "artifact", "Verified artifact", "The original artifact kind with checked local files.")], category="verify"))
    ops[-1]["owned_input_views"] = True
    ops.append(operation("verify_inputs", "Prepare shared model inputs",
        "Transfer and verify all connected model inputs on CPU before GPU work. Connect its report to the After port of each model action. Checked local copies can be reused by later actions.",
        [port("artifacts", "artifact", "Model inputs", "Connect the models, datasets, caches and checkpoints needed by the model actions.", multiple=True)],
        [port("report", "report", "Input preparation", "Complete checked input identities. This step does not accept a model for production.")], category="verify"))
    ops[-1]["owned_input_views"] = True
    ops.append(operation("inspect", "Inspect source data", "Show source columns, examples, size and file counts.",
                         [port("artifact", "artifact", "Source", "Files to inspect.")],
                         [port("report", "report", "Data summary", "Measured file metadata and input examples.")], category="verify"))
    archive = {
        "member_root": field("Directory in archive", "Optional directory to use inside the archive. Empty uses all regular files. Special files are rejected.", default=""),
        "member_patterns": field("Files to extract", "Match paths inside the selected directory, such as *.jsonl or audio/*. All archive paths are checked before extraction.", "array", minItems=1, maxItems=64, uniqueItems=True, items={"type": "string", "minLength": 1, "maxLength": 1024}, default=["*"]),
        "max_expanded_gib": field("Expanded size limit · GiB", "Maximum size of selected files after decompression. NAIM checks this limit and available space before writing. Later preparation can need additional space.", "number", minimum=.001, maximum=8192, default=100),
        "max_entries": field("Archive entry limit", "Maximum headers to inspect, including unselected files and directories. Raise this for large speech corpora; path, link and size checks remain enabled.", "integer", minimum=1, maximum=10000000, default=1000000),
        "skip_tar_links": field("Skip tar links", "Ignore contained tar aliases without creating or reading their targets. Link paths and targets must still be relative and contained. Default rejects all links; zip links and special files always fail.", "boolean", default=False),
    }
    ops.append(operation("unpack", "Unpack source archive", "Expand one checked ZIP or TAR archive, including compressed TAR, before dataset preparation. No GPU is used.",
                         [port("dataset", "dataset", "Source archive", "One archive file from storage, browser upload or a remote source.")],
                         [port("dataset", "dataset", "Expanded source files", "Checked records and media files with the original archive identity.")], archive))
    prepare = {
        "format": field("Input format", "Select the source file format, or use automatic detection for one file format.", enum=["auto", "json", "csv", "parquet", "imagefolder", "audiofolder", "videofolder"], default="auto"),
        "record_files": field("Record files by source split", "Optional relative file patterns for each original split, for example train: [records/train-*.jsonl]. Empty detects standard split names. JSON, CSV and Parquet readers exclude other file formats, including media assets.", "object", additionalProperties={"type": "array", "items": {"type": "string", "minLength": 1}, "minItems": 1}, default={}),
        "row_limits": field("Source split sample limits", "Optional maximum rows for each mapped source split, for example train: 16, validation: 4, test: 4. Take the first rows in source order. Empty keeps all rows. Small samples are useful for resource checks; they do not prove quality on the complete source.", "object", properties={
            "train": field("Training row limit", "Keep at most this many training rows in source order. Leave empty to keep all training rows.", "integer", minimum=1),
            "validation": field("Development row limit", "Keep at most this many development rows. A sample does not measure complete-source quality.", "integer", minimum=1),
            "test": field("Test row limit", "Keep at most this many held-out rows. A sample is a separate test version and does not replace a complete-source check.", "integer", minimum=1)}, additionalProperties=False, default={}, **{"x-naim-order": ["train", "validation", "test"]}),
        "field_mapping": field("Column mapping", "Map each output field name to an existing input column. Empty keeps all columns.", "object", additionalProperties={"type": "string"}, default={}),
        "split_mode": field("Dataset splits", "Keep official source splits, or create new splits from training-only source data.", enum=["preserve", "create"], default="preserve"),
        "split_mapping": field("Source split names", "Select the source names used for training, validation and the final held-out test.", "object", properties={
            "train": field("Training split", "Source partition used for weight updates.", default="train"),
            "validation": field("Development split", "Source partition used for model selection.", default="validation"),
            "test": field("Test split", "Independent partition reserved for final tests.", default="test")}, default={"train": "train", "validation": "validation", "test": "test"}, additionalProperties=False, **{"x-naim-order": ["train", "validation", "test"]}),
        "validation_fraction": field("Development fraction", "Fraction reserved for selection when creating new splits.", "number", minimum=0, maximum=.9, default=.1),
        "test_fraction": field("Test fraction", "Fraction reserved for final testing when creating new splits.", "number", minimum=0, maximum=.9, default=.1),
        "group_column": field("Group column", "Keep related rows, such as one speaker or subject, in the same new split.", default=""),
        "time_column": field("Time column", "Create chronological splits for forecasting. Use either a time column or a group column.", default=""),
        "file_columns": field("Media file columns", "Columns containing relative paths to source image, audio or video files.", "array", items={"type": "string"}, default=[]),
        "dedup_columns": field("Duplicate comparison fields", "Output fields used to detect duplicate content. Empty compares all mapped fields.", "array", items={"type": "string"}, default=[]),
        "deduplicate": field("Remove duplicate training rows", "Exclude repeated training content and training rows that occur in a held-out split. Preserve official evaluation rows.", "boolean", default=True),
        "seed": field("Sampling seed", "Repeat the same group and row partition when creating new splits.", "integer", minimum=0, default=42),
    }
    ops.append(operation("prepare", "Prepare training dataset", "Map fields, preserve or create independent splits, and save a checked version.",
                         [port("dataset", "dataset", "Source dataset", "Original records and source files.")],
                         [port("dataset", "dataset", "Prepared dataset", "Versioned training, development and test data.", formats=["naim-records-v1"]),
                          port("report", "report", "Data checks", "Split counts, column mapping and preparation settings.")], prepare))
    ops.append(operation("speech_dataset", "Prepare speech audio", "Decode all audio, convert it to 16 kHz mono, check split isolation and build the training vocabulary from training rows only.",
                         [port("dataset", "dataset", "Prepared records", "Map transcript and audio columns first.", formats=["naim-records-v1"], splits=["train", "validation", "test"])],
                         [port("dataset", "dataset", "Speech dataset", "Checked native speech data and its transfer archive.", formats=["naim-speech-dataset-v1"])], {
                             "audio_column": field("Audio column", "The mapped column with an audio asset path.", default="audio"),
                             "text_column": field("Transcript column", "The mapped column with the spoken words.", default="text"),
                             "language_column": field("Language column", "Optional column with each recording's language code.", default="language"),
                             "language": field("Default language", "Language code used when the language column is empty.", default=""),
                             "speaker_column": field("Speaker column", "Optional speaker identity. A speaker cannot occur in different splits.", default="speaker_id"),
                             "vocabulary_size": field("Maximum training vocabulary", "Maximum number of distinct training words, plus the unknown token. Final test transcripts do not enter the vocabulary.", "integer", minimum=1, maximum=1000000, default=100000)}))
    binding = lambda key: {"$input": key}
    node = lambda key, method, parameters, x: {"id": key, "type": "runtime.self." + method,
        "settings": {"node_name": binding("storage"), "parameters": parameters}, "position": {"x": x, "y": 0}}
    source_values = {key: binding(key) for key in sources}
    prepare_values = {key: binding(key) for key in prepare}
    plan = {"id": "prepare_dataset", "label": "Prepare a versioned dataset", "budget_hint_hours": 0,
            "description": "Get source files on storage, inspect their fields, and create a checked dataset with independent training, development and test splits.",
            "parameters": {"type": "object", "additionalProperties": False,
                "properties": {"storage": field("Dataset storage node", "The registered storage node that downloads and prepares the dataset.", format="naim:storage"), **sources, **prepare},
                "required": ["storage", "source_type", "source"]},
            "graph": {"nodes": [node("source", "fetch_dataset", source_values, 0), node("inspect", "inspect", {}, 330), node("prepare", "prepare", prepare_values, 660)],
                      "edges": [{"source": "source", "sourceHandle": "output", "target": "inspect", "targetHandle": "artifact"},
                                {"source": "source", "sourceHandle": "output", "target": "prepare", "targetHandle": "dataset"},
                                {"source": "inspect", "sourceHandle": "report", "target": "prepare", "targetHandle": "after"}]}}
    plan["parameters"]["properties"]["credential_profile"] = {**sources["credential_profile"], "x-naim-resource": {
        "collection": "credential_profiles", "allow_empty": True, "match_parameter": {"node_name": "storage", "kind": "source_type"}}}
    plan["parameters"]["x-naim-order"] = ["storage", "source_type", "source", "credential_profile", "revision", "configuration", "include_patterns", "endpoint_url", "format", "field_mapping", "split_mode", "split_mapping", "group_column", "time_column", "*"]
    plan["parameters"]["x-naim-primary"] = ["storage", "source_type", "source", "format", "split_mode"]
    archive_plan = deepcopy(plan)
    archive_plan.update(id="prepare_archive_dataset", label="Prepare a dataset from an archive",
        description="Choose or upload one ZIP or TAR source. Expand its records and media, inspect the source, then prepare independent training, development and test splits.")
    archive_plan["parameters"]["properties"].update(archive)
    archive_plan["parameters"]["x-naim-order"] = ["storage", "source_type", "source", "member_root", "max_expanded_gib", "format", "split_mode", "*"]
    archive_plan["parameters"]["x-naim-primary"] = ["storage", "source_type", "source", "member_root", "max_expanded_gib", "format", "split_mode"]
    archive_plan["graph"]["nodes"].insert(1, node("unpack", "unpack", {key: binding(key) for key in archive}, 330))
    for action in archive_plan["graph"]["nodes"][2:]:
        action["position"]["x"] += 330
    for edge in archive_plan["graph"]["edges"]:
        if edge["source"] == "source":
            edge.update(source="unpack", sourceHandle="dataset")
    archive_plan["graph"]["edges"].insert(0, {"source": "source", "sourceHandle": "output", "target": "unpack", "targetHandle": "dataset"})
    resource = lambda pointer: {"$resource": {"collection": "packages", "input": "package", "pointer": pointer}}
    restore_plan = {"id": "import_package", "label": "Import a saved training package", "budget_hint_hours": 0,
        "description": "Choose a published model or prepared dataset by name. Verify its retained archive on storage and make it available as a reusable graph input. No model computation is started.",
        "parameters": {"type": "object", "properties": {"package": field("Saved package", "Select a complete model or a self-contained prepared dataset from an earlier run.", **{"x-naim-resource": {"collection": "packages"}})}, "required": ["package"], "additionalProperties": False},
        "graph": {"nodes": [{"id": "restore", "type": "runtime.self.restore_package", "position": {"x": 0, "y": 0},
            "settings": {"node_name": resource("/node_name"), "parameters": resource("/parameters")}}], "edges": []}}
    return {"schema_version": 1, "id": "naim-files", "version": "19", "label": "NAIM data and artifacts",
            "description": "Versioned data acquisition, preparation and transfer without model computation.",
            "image": image, "families": ["any"], "operations": ops, "plans": [plan, archive_plan, restore_plan]}

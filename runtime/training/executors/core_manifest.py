"""Build the file-operation manifest for an immutable Training image."""


def field(title, description, kind="string", **values):
    return {"type": kind, "title": title, "description": description, **values}


def port(key, kind, label, description, **values):
    return {"key": key, "type": kind, "label": label, "description": description, **values}


def operation(name, label, description, inputs, outputs, properties=None, required=None, category="prepare", gpu=False, entrypoint=None):
    return {"id": name, "label": label, "description": description,
            "entrypoint": entrypoint or ["python3", "-m", "executors.core"],
            "inputs": inputs, "outputs": outputs,
            "parameters": {"type": "object", "properties": properties or {}, "required": required or [], "additionalProperties": False},
            "resources": {"gpu": gpu, "min_gpu_memory_mb": 1024 if gpu else 0, "min_host_memory_mb": 1024, "min_disk_mb": 1024},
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
    ops.append(operation("materialize", "Prepare artifact on node", "Transfer and verify an artifact before model computation.",
                         [port("artifact", "artifact", "Artifact", "A versioned model, dataset or cache.")],
                         [port("output", "artifact", "Verified artifact", "The original artifact kind with checked local files.")], category="verify"))
    ops.append(operation("inspect", "Inspect source data", "Show source columns, examples, size and file counts.",
                         [port("artifact", "artifact", "Source", "Files to inspect.")],
                         [port("report", "report", "Data summary", "Measured file metadata and input examples.")], category="verify"))
    prepare = {
        "format": field("Input format", "Select the source file format, or use automatic detection for one file format.", enum=["auto", "json", "csv", "parquet", "imagefolder", "audiofolder", "videofolder"], default="auto"),
        "field_mapping": field("Column mapping", "Map each output field name to an existing input column. Empty keeps all columns.", "object", additionalProperties={"type": "string"}, default={}),
        "split_mode": field("Dataset splits", "Keep official source splits, or create new splits from training-only source data.", enum=["preserve", "create"], default="preserve"),
        "split_mapping": field("Source split names", "Select the source names used for training, validation and the final held-out test.", "object", properties={
            "train": field("Training split", "Source partition used for weight updates.", default="train"),
            "validation": field("Development split", "Source partition used for model selection.", default="validation"),
            "test": field("Test split", "Independent partition reserved for final tests.", default="test")}, default={"train": "train", "validation": "validation", "test": "test"}, additionalProperties=False),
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
        "settings": {"node_name": binding("storage"), "max_minutes": 120, "parameters": parameters}, "position": {"x": x, "y": 0}}
    source_values = {key: binding(key) for key in sources}
    prepare_values = {key: binding(key) for key in prepare}
    plan = {"id": "prepare_dataset", "label": "Prepare a versioned dataset",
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
    return {"schema_version": 1, "id": "naim-files", "version": "2", "label": "NAIM data and artifacts",
            "description": "Versioned data acquisition, preparation and transfer without model computation.",
            "image": image, "families": ["any"], "operations": ops, "plans": [plan]}

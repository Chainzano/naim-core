"""Reuse the speech catalogue's field definitions in registered methods."""
from executors.core_manifest import build as files, field, operation, port


def parameters(catalogue, kind):
    block = next(item for item in catalogue["blocks"] if item["type"] == kind)
    properties = {}
    for item in block["fields"]:
        name, kind = item["key"], item["type"]
        if kind in {"node", "gpus", "feature_cache"} or name in {"max_minutes", "method"}: continue
        methods = item.get("when", {}).get("method", [])
        if methods and not set(methods) & {"ctc_head", "ctc_lora"}: continue
        if kind == "select":
            value = field(item["label"], item["help"], oneOf=[{"const": choice[0], "title": choice[1]} for choice in item["options"]], default=item["default"])
        elif kind in {"string_list", "number_list"}:
            value = field(item["label"], item["help"], "array", items={"type": "string" if kind == "string_list" else "number"}, default=item["default"])
        elif kind in {"source_weights", "named_limits"}:
            value = field(item["label"], item["help"], "object", additionalProperties={"type": "number", "minimum": 0}, default=item["default"])
        else:
            value = field(item["label"], item["help"], "string" if kind == "split" else kind, default=item["default"])
            for source, target in [("min", "minimum"), ("max", "maximum")]:
                if source in item: value[target] = item[source]
        properties[name] = value
    return properties


def build(image, catalogue):
    dataset = port("dataset", "dataset", "Speech data", "A complete checked 16 kHz speech dataset or a mixture with checked source dependencies.", formats=["naim-speech-dataset-v1", "naim-speech-mixture-v1"])
    model = port("model", "model", "Audio model or reader", "A compatible Gemma audio model or a saved reader package.")
    features = port("features", "cache", "Audio features", "Complete caches or a checked feature set. Together they must cover all requested recordings with the same encoder and layer.", formats=["gemma-audio-features-v1", "gemma-audio-feature-set-v1"], required=False, multiple=True)
    props = parameters(catalogue, "train")
    props["recovery_save_steps"]["type"] = "integer"
    props["method"] = field("Training method", "Train the reader with a frozen encoder, audio LoRA, or selected upper audio layers.", oneOf=[{"const": "ctc_head", "title": "Frozen encoder and reader"}, {"const": "ctc_lora", "title": "Audio encoder LoRA"}, {"const": "ctc_partial_encoder", "title": "Upper audio layers and reader"}], default="ctc_head")
    props["trainable_encoder_layers"] = field("Upper audio layers", "Number of upper encoder layers to train in the upper-layer method. Other encoder parameters stay frozen. Requires raw audio.", "integer", minimum=1, default=2)
    props["encoder_learning_rate"] = field("Encoder learning rate", "Learning rate for selected audio layers. The reader uses its own learning rate.", "number", exclusiveMinimum=0, default=1e-7)
    props["profile_only"] = field("Resource profile only", "A short resource check cannot accept the model for automatic use.", "boolean", default=False)
    props["reader_initialization"] = field("Reader initialization", "Keep the full saved reader, or retain only its audio-to-reader body and train a new subword head and training-only vocabulary.", enum=["full", "body"], default="full")
    props["reference_retention_weight"] = field("Reference retention weight", "Add a frozen reference reader's probability targets to training loss. Zero disables retention. Requires full reader initialization and a connected reference.", "number", minimum=0, maximum=10, default=0)
    props["reference_retention_temperature"] = field("Reference temperature", "Smooth reference and candidate probabilities before comparing them. Training scales this loss by temperature squared.", "number", minimum=.1, maximum=20, default=2)
    props["reference_retention_languages"] = field("Retained languages", "Apply reference loss only to training rows with these language codes. Validation and final tests do not supply training targets.", "array", uniqueItems=True, maxItems=16, items={"type": "string", "pattern": "^[a-z]{2,3}$"}, default=[])
    props["teacher_loss_weight"] = field("Text teacher loss weight", "Add CTC loss from checked training-only teacher text. Human transcripts remain the supervised target. Zero disables transfer. Unknown teacher words are reported and excluded from this extra loss.", "number", minimum=0, maximum=10, default=0)
    props["teacher_feature_weight"] = field("Acoustic teacher weight", "Compare temporal similarities in the reader and a frozen teacher. Human transcripts remain unchanged. Zero disables this experimental loss; no teacher is needed at inference.", "number", minimum=0, maximum=10, default=0)
    props["teacher_feature_points"] = field("Teacher comparison points", "Maximum evenly spaced frames per recording used for the similarity matrix. More points increase training compute. Valid frames only; teacher and reader widths can differ.", "integer", minimum=2, maximum=256, default=64)
    props["teacher_feature_languages"] = field("Acoustic transfer languages", "Apply acoustic transfer only to these training languages. Choose explicit languages when the weight is positive. Other languages keep their existing losses.", "array", uniqueItems=True, maxItems=16, items={"type": "string", "pattern": "^[a-z]{2,3}$"}, default=[])
    props["word_correction_rank"] = field("Learned word correction", "Zero keeps the selected reader unchanged. A positive rank adds a small learned correction to word scores, initially zero. Existing corrections retain their saved rank. Word dictionary only; larger ranks add memory and compute.", "integer", minimum=0, maximum=64, default=0)
    props["word_sampling_exponent"] = field("Rare word sampling", "Prefer training clips with less frequent words inside each source and language. Zero keeps the existing sampling. Counts use training text only.", "number", minimum=0, maximum=1, default=0)
    props["word_sampling_max_boost"] = field("Maximum sampling change", "Bound each clip's sampling change relative to its existing probability. Source and language totals stay fixed. One disables the change.", "number", minimum=1, maximum=10, default=4)
    props["word_sampling_languages"] = field("Sampling languages", "Apply rare word sampling only to these training languages. Empty selects all languages. Other languages keep their existing clip probabilities.", "array", uniqueItems=True, maxItems=16, items={"type": "string", "pattern": "^[a-z]{2,3}$"}, default=[])
    props["max_steps"] = field("Optimizer step limit", "Maximum updates. The action time limit can stop training earlier.", "integer", default=100, minimum=1)
    props["checkpoint_selection"]["default"] = "post_calibration"
    props["decoder"]["default"] = "word_embeddings"
    props["decoder"]["oneOf"].append({"const": "saved", "title": "Keep selected reader decoder"})
    props["decoder"]["description"] += " Keep selected reader decoder continues a checked word or subword reader without a separate branch. It requires full reader initialization."
    props["vocab_size"] = field("New subword vocabulary size", "Maximum SentencePiece tokens when creating a subword head from training text. Byte fallback is included. Full reader continuation keeps its saved vocabulary.",
                               "integer", minimum=512, maximum=65536, default=2048)
    train = operation("train", "Train Gemma audio reader", "Reuse the native CUDA reader trainer through the shared executor protocol.",
        [model, {**dataset, "splits": ["train", "validation"]}, features], [port("model", "model", "Reader", "The full reader package.", formats=["gemma-audio-reader-v1"]),
                                   port("checkpoints", "checkpoint", "Reader snapshots", "Exact saved reader tensors for calibrated comparison.", formats=["speech-reader-snapshots-v1"])], props,
        category="train", gpu=True, entrypoint=["python3", "-m", "executors.speech"])
    train["inputs"].append(port("vocabulary_model", "model", "Word-vector encoder",
        "The full base text encoder. Connect it when extending a saved reader dictionary. New vectors run on CUDA; existing vectors and word IDs stay fixed.", required=False))
    train["inputs"].append(port("word_dictionary", "dataset", "New word dictionary",
        "Optional training-only extension for this exact reader and dataset. Choose dictionary extension and connect the full Word-vector encoder. Audio data and feature caches stay unchanged.",
        formats=["speech-word-dictionary-v1"], required=False))
    train["resources"]["distributed"] = True
    train["inputs"].append(port("retention_reference", "model", "Frozen reference reader",
        "Retain this reader's behavior on selected training languages. Word IDs and vectors must remain an unchanged prefix, or the subword tokenizer must match exactly. Cached features require the same frozen encoder.", formats=["gemma-audio-reader-v1"], required=False))
    train["inputs"].append(port("teacher_targets", "dataset", "Teacher text targets",
        "Complete train-only targets for this exact dataset, with checked source PCM and file identities.", formats=["speech-teacher-targets-v1"], required=False))
    train["inputs"].append(port("teacher_features", "cache", "Acoustic teacher features",
        "Complete training-only acoustic features bound to this exact dataset and teacher. No text labels are replaced.",
        formats=["speech-teacher-features-v1"], required=False))
    from speech_training_checkpoint import FORMAT
    train["inputs"].append(port("checkpoint", "checkpoint", "Resume speech training",
        "Continue from the last saved step. Keep the same model, data and settings. The checkpoint retains the optimizer, vocabulary, selection rules and saved readers used for comparison.",
        formats=[FORMAT], required=False))
    train["outputs"].append(port("checkpoint", "checkpoint", "Complete speech training checkpoint",
        "Native training state and portable speech selection state. Reader snapshots are separate and contain weights only.",
        formats=[FORMAT], required=False))
    cache_props = parameters(catalogue, "cache"); cache_props["decoder"]["default"] = "word_embeddings"
    cache_props["feature_split"] = field("Feature partitions", "Extract training and development features, or only development features for an independent check dataset.", enum=["train_and_validation", "validation"], default="train_and_validation")
    cache = operation("features", "Extract Gemma audio features", "Compute reusable encoder features on CUDA before reader training.",
        [model, dataset], [port("features", "cache", "Audio features", "Complete indexed feature shards.", formats=["gemma-audio-features-v1"])], cache_props,
        category="prepare", gpu=True, entrypoint=["python3", "-m", "executors.speech"])
    calibration = operation("calibrate", "Compare calibrated readers", "Compare every saved snapshot on complete development data. Final test data does not select weights.",
        [model, {**dataset, "splits": ["validation"]}, port("checkpoints", "checkpoint", "Reader snapshots", "Saved frozen-reader candidates.", formats=["speech-reader-snapshots-v1"], required=False),
         port("baseline", "model", "Development reference", "A reference checked on the same development dataset.", required=False)],
        [port("model", "model", "Calibrated reader", "The exact selected calibrated model.", formats=["gemma-audio-reader-v1"])], parameters(catalogue, "calibrate"),
        category="calibrate", gpu=True, entrypoint=["python3", "-m", "executors.speech"])
    check = operation("evaluate", "Check speech reader", "Load the reader on CUDA and evaluate every selected held-out recording.",
        [{**model, "formats": ["gemma-audio-reader-v1"]}, dataset,
         port("baseline", "report", "Reference speech check", "Optional complete reference on the same recordings and scoring rules. Also produce the checked quality comparison.", required=False)],
        [port("report", "report", "Speech checks", "Complete WER, CER, loading and timing measurements."),
         port("predictions", "dataset", "Retained predictions", "Complete per-record evidence for CPU error analysis.", formats=["speech-predictions-v1"]),
         port("comparison", "report", "Quality comparison", "Per-language WER change against the connected reference. Produced only when a reference is connected.", required=False)], parameters(catalogue, "evaluate"),
        category="evaluate", gpu=True, entrypoint=["python3", "-m", "executors.speech"])
    for item in [train, cache, calibration, check]: item["resources"].update(min_gpu_memory_mb=8192, min_host_memory_mb=8192, min_disk_mb=32768)
    # Checks read the prepared payloads and write record views and reports.
    # Calibration also retains reader candidates and exports one full model.
    # Missing input downloads and node safety reserves are checked separately.
    check["resources"]["min_disk_mb"] = 4096
    calibration["resources"]["min_disk_mb"] = 8192
    calibration["resources"]["disk_usage"].update(
        model_multiplier=2, checkpoint_multiplier=2, checkpoint_copies=0)
    check["check_action"] = "evaluate"
    check["metrics"] = [{"key": "wer", "label": "Word error rate · fraction", "direction": "minimize", "unit": ""}]
    comparison = operation("compare", "Compare speech quality", "Compare complete language WER on the same recordings and normalizer. Final tests must not select weights.",
        [port("baseline", "report", "Reference check", "Complete speech evaluation of the starting model."),
         port("candidate", "report", "Candidate check", "Complete speech evaluation on the same data.")],
        [port("report", "report", "Measured quality change", "Per-language relative WER reduction and absolute WER change as fractions.")],
        category="evaluate", entrypoint=["python3", "-m", "speech_quality"])
    manifest = {"schema_version": 1, "id": "naim-speech", "version": "55", "label": "Gemma audio readers",
                "description": "Frozen-reader and audio LoRA methods with reusable features and complete calibrated comparisons.",
                "image": image, "families": ["stt"], "operations": [train, check, cache, calibration, comparison]}
    from executors.framework_plans import build as plan
    generated = plan(manifest, feature_stage="features")
    speech_data = next(item for item in files(image)["operations"] if item["id"] == "speech_dataset")
    generated["parameters"]["properties"]["speech_data"] = {**speech_data["parameters"], "title": "Speech data conversion", "description": speech_data["description"], "default": {}}
    generated["parameters"]["properties"]["speech_data"]["x-naim-primary"] = ["audio_column", "text_column", "language"]
    graph = generated["graph"]
    graph["edges"] = [edge for edge in graph["edges"] if not (edge["target"] == "test" and edge["targetHandle"] == "features")]
    graph["edges"].append({"source": "model-ready", "sourceHandle": "output", "target": "features", "targetHandle": "model"})
    shared = sorted(set(cache_props) & set(props))
    for block in graph["nodes"]:
        if block["id"] == "features": block["settings"]["parameters"] = {"$input": "training", "pick": shared}
    graph["nodes"].append({"id": "speech-data", "type": "runtime.naim-files.speech_dataset", "position": {"x": 0, "y": 0},
                           "settings": {"node_name": {"$input": "storage"}, "parameters": {"$input": "speech_data"}}})
    for edge in graph["edges"]:
        if edge["source"] == "prepare" and edge["target"] == "data-ready": edge.update(source="speech-data", sourceHandle="dataset")
    graph["edges"].append({"source": "prepare", "sourceHandle": "dataset", "target": "speech-data", "targetHandle": "dataset"})
    generated["parameters"]["properties"]["calibration"] = {**calibration["parameters"], "title": "Calibration and retention limits", "description": calibration["description"], "default": {}}
    generated["parameters"]["properties"]["calibration"]["x-naim-primary"] = [key for key in ["checkpoint_mode", "max_checkpoint_candidates"] if key in calibration["parameters"]["properties"]]
    order = generated["parameters"]["x-naim-order"]
    order.insert(order.index("training"), "speech_data")
    order[order.index("quality_metric"):order.index("quality_metric")] = ["calibration"]
    graph["nodes"].append({"id": "calibration", "type": "runtime.self.calibrate", "position": {"x": 0, "y": 0}, "settings": {
        "node_name": {"$input": "node"}, "gpu_ids": {"$input": "gpus"}, "parameters": {"$input": "calibration"}}})
    for edge in graph["edges"]:
        if edge["source"] == "train" and edge["sourceHandle"] == "model": edge["source"] = "calibration"
    graph["edges"].extend([{"source": "train", "sourceHandle": "model", "target": "calibration", "targetHandle": "model"},
                           {"source": "train", "sourceHandle": "checkpoints", "target": "calibration", "targetHandle": "checkpoints"},
                           {"source": "data-ready", "sourceHandle": "output", "target": "calibration", "targetHandle": "dataset"}])
    import copy
    generated["id"] = "frozen_reader"
    generated["label"] = "Gemma audio · frozen reader path"
    generated["parameters"]["properties"]["training"]["properties"]["method"] = {**props["method"], "const": "ctc_head", "default": "ctc_head"}
    next(block for block in generated["graph"]["nodes"] if block["id"] == "train")["settings"]["parameters"] = {
        "$merge": [{"$input": "training"}, {"method": "ctc_head"}]}
    lora = copy.deepcopy(generated)
    lora["id"] = "audio_lora"; lora["label"] = "Gemma audio · encoder LoRA path"
    lora["parameters"]["properties"]["training"]["properties"]["method"] = {**props["method"], "const": "ctc_lora", "default": "ctc_lora"}
    next(block for block in lora["graph"]["nodes"] if block["id"] == "train")["settings"]["parameters"] = {
        "$merge": [{"$input": "training"}, {"method": "ctc_lora"}]}
    lora["graph"]["nodes"] = [block for block in lora["graph"]["nodes"] if block["id"] != "features"]
    lora["graph"]["edges"] = [edge for edge in lora["graph"]["edges"] if edge["source"] != "features" and edge["target"] != "features"]
    from executors.framework_plans import saved_dataset
    formats = ["naim-speech-dataset-v1", "naim-speech-mixture-v1"]
    manifest["plans"] = [generated, saved_dataset(generated, formats), lora, saved_dataset(lora, formats)]
    corpus = operation("prepare_source", "Prepare a speech source",
        "Download a pinned Parquet speech source on storage. Keep partitions, recording identities and licenses, resample speech to mono 16 kHz and retain the original rate. Optional literal transcript filters define a reported subset. Publish files without a second transfer archive.", [],
        [port("dataset", "dataset", "Prepared speech", "Complete source audio and records with checked Training, development and held-out partitions.", formats=["naim-speech-dataset-v1"])], {
            "repository": field("Repository", "Hugging Face dataset repository.", minLength=1),
            "revision": field("Data revision", "Pinned source commit, including a Parquet conversion commit when needed.", pattern="^[a-f0-9]{40}$"),
            "source_card_revision": field("Dataset card revision", "Pinned source card commit. Empty uses the data revision.", pattern="^$|^[a-f0-9]{40}$", default=""),
            "name": field("Source name", "Stable name used by sampling and per-source measurements.", pattern="^[a-zA-Z0-9][a-zA-Z0-9_-]*$"),
            "version": field("Dataset version", "Name for this new prepared source version.", minLength=1),
            "language": field("Language", "Language code for every recording in this source.", minLength=2),
            "purpose": field("Source purpose", "Training requires official train, development and test partitions. Confirmation permits only test data and does not build a vocabulary from it.", enum=["training", "confirmation"], default="training"),
            "partitions": field("Official partitions", "Map repository file prefixes to Training, development, test and optional additional held-out subsets. Test records never build the vocabulary.", "array", minItems=1, maxItems=32, items={"type": "object", "properties": {
                "prefix": {"type": "string", "minLength": 1}, "split": {"type": "string", "pattern": "^[a-z][a-z0-9_-]*$"}, "subset": {"type": "string", "minLength": 1}}, "required": ["prefix", "split", "subset"], "additionalProperties": False}),
            "columns": field("Source columns", "Map audio, text and optional source ID, speaker, original text and time offsets to Parquet columns. Empty optional columns remain unverified.", "object", properties={key: {"type": "string"} for key in ["audio", "text", "id", "speaker", "original_text", "duration_start", "duration_end"]}, required=["audio", "text"], additionalProperties=False),
            "max_train_hours": field("Maximum Training audio hours", "Select a stable duration sample of Training audio. Zero keeps all eligible Training recordings; held-out sets stay complete.", "number", minimum=0, default=0),
            "sample_seed": field("Sample seed", "Repeatable selection for a bounded Training sample.", "integer", minimum=0, default=42),
            "vocabulary_size": field("Maximum Training words", "Build words only from retained Training transcripts. Development and test transcripts do not add words.", "integer", minimum=1, maximum=1000000, default=229457),
            "license": field("Source license", "License from the source card. NAIM retains that card with the prepared files.", default="See source dataset card"),
            "license_url": field("License reference", "Optional publisher page for the source license.", default=""),
            "exclude_text_values": field("Excluded transcript values", "Drop a source recording when its full transcript matches a declared value. Matching ignores case and surrounding spaces. Human transcripts of retained recordings stay unchanged.", "array", maxItems=64, uniqueItems=True, items={"type": "string", "minLength": 1, "maxLength": 512}, default=[]),
            "exclude_text_fragments": field("Excluded transcript fragments", "Drop a recording when its transcript contains a declared literal fragment, such as an annotation marker. Matching ignores case. No regular expressions or transcript rewrites run.", "array", maxItems=64, uniqueItems=True, items={"type": "string", "minLength": 1, "maxLength": 512}, default=[]),
        }, ["repository", "revision", "name", "version", "language", "partitions", "columns"], category="source", entrypoint=["python3", "-m", "executors.speech_source"])
    corpus["resources"].update(min_disk_mb=32768, min_host_memory_mb=4096)
    manifest["operations"].append(corpus)
    manifest["operations"].append(operation("mix_sources", "Mix speech sources",
        "Keep source audio once, combine checked records, remove held-out overlap and assign sampling weights. A starting reader can retain its existing word IDs.",
        [port("sources", "dataset", "Prepared sources", "Connect each named source once. Source names must match the sampling weights.", multiple=True, formats=["naim-speech-dataset-v1"]),
         port("vocabulary_model", "model", "Starting vocabulary", "Optional reader whose word IDs must stay fixed. New words come from Training text and declared independent word lists.", required=False, formats=["gemma-audio-reader-v1"])],
        [port("dataset", "dataset", "Speech mixture", "Checked source references, protected held-outs and a Training-only vocabulary.", formats=["naim-speech-mixture-v1"])], {
            "version": field("Mixture version", "Name for this newly prepared mixture.", minLength=1),
            "sampling_weights": field("Source sampling weights", "Positive example-sampling weights keyed by each source name. Weights need not add to one.", "object", minProperties=2, maxProperties=32, additionalProperties={"type": "number", "exclusiveMinimum": 0}),
            "vocabulary_languages": field("Independent word lists", "Optional language lists from wordfreq. Development and test transcripts do not add words.", "array", items={"type": "string"}, default=[]),
            "vocabulary_max_additions": field("Maximum new words", "Maximum additions to the retained starting dictionary, from Training text and declared word lists.", "integer", minimum=1, maximum=1000000, default=229457),
        }, ["version", "sampling_weights"], entrypoint=["python3", "-m", "executors.speech_source"]))
    from executors.punctuation_manifest import operations
    manifest["operations"].extend(operations())
    manifest["operations"].append(operation("common_voice", "Prepare Common Voice checks",
        "Read pinned official dev/test transcripts and audio archives on storage. No remote dataset code runs. Test speakers and PCM duplicates are excluded from development data.",
        [port("source", "dataset", "Pinned source files", "Connect repository files with transcript/<language>/{dev,test}.tsv and audio/<language>/{dev,test}/*.tar.")],
        [port("dataset", "dataset", "Independent speech checks", "Official development and test partitions, without training rows.", formats=["naim-speech-dataset-v1"])],
        {"languages": field("Languages", "Language directory names to prepare from the pinned source.", "array", minItems=1, maxItems=16,
                            uniqueItems=True, items={"type": "string", "pattern": "^[a-zA-Z][a-zA-Z_-]{1,15}$"})}, ["languages"],
        entrypoint=["python3", "-m", "executors.speech_corpus"]))
    manifest["operations"][-1]["resources"].update(min_disk_mb=32768, min_host_memory_mb=4096)
    manifest["operations"].append(operation("common_voice_train", "Prepare Common Voice training",
        "Prepare a bounded speaker-balanced sample of official train audio from connected pinned archives on storage. Exclude protected checks and all official dev/test speakers and text. Report the connected shard scope.",
        [port("source", "dataset", "Pinned source files", "Repository files with transcript/<language>/{train,dev,test}.tsv and selected audio/<language>/train/*.tar."),
         port("checks", "dataset", "Protected speech checks", "All existing development, test and regression partitions. Training rows in this input are not used.", formats=["naim-speech-dataset-v1", "naim-speech-mixture-v1"])],
        [port("dataset", "dataset", "Additional training speech", "Self-contained training audio. Combine it with the protected base dataset through Add speech training data.", formats=["naim-speech-dataset-v1"])], {
            "languages": field("Languages", "Language directories in the pinned source.", "array", minItems=1, maxItems=16, uniqueItems=True, items={"type": "string", "pattern": "^[a-zA-Z][a-zA-Z_-]{1,15}$"}),
            "max_train_hours": field("Maximum audio hours per language", "Hard duration limit per language. Fewer hours can remain after overlap removal and speaker limits.", "number", exclusiveMinimum=0, default=20),
            "max_recordings_per_speaker": field("Recordings per speaker", "Visit each speaker once per round and retain at most this many recordings per speaker.", "integer", minimum=1, default=100),
            "sample_seed": field("Sample seed", "Stable ordering for speakers and their recordings.", "integer", minimum=0, default=42)}, ["languages", "max_train_hours", "max_recordings_per_speaker", "sample_seed"],
        category="source", entrypoint=["python3", "-m", "executors.speech_corpus_training"]))
    manifest["operations"][-1]["resources"].update(min_disk_mb=32768, min_host_memory_mb=8192)
    manifest["operations"].append(operation("manifest_train", "Prepare manifest training audio",
        "Read selected training JSONL manifests on storage. Keep human text and source evidence. Exclude prior recordings and text, and all known held-out speakers. Existing training speakers can supply new utterances.",
        [port("source", "dataset", "Checked corpus files", "Unpacked audio files. Include the training manifests here or connect Separate manifests."),
         port("manifests", "dataset", "Separate manifests", "Optional checked JSONL files when the metadata and audio are separate. Audio paths are resolved from Checked corpus files.", required=False),
         port("source_card", "dataset", "Source card", "Pinned upstream README.md retained with the prepared data."),
         port("checks", "dataset", "Prior speech data", "Connect every prior training and held-out dataset, including previous independent checks, for overlap removal.", multiple=True, formats=["naim-speech-dataset-v1", "naim-speech-mixture-v1"])],
        [port("dataset", "dataset", "Additional training speech", "Self-contained checked audio with original transcripts.", formats=["naim-speech-dataset-v1"])], {
            "manifest_files": field("Training manifests", "Paths are relative to Separate manifests when connected, otherwise to Checked corpus files. Select training data only. Paths and checksums are retained.", "array", minItems=1, uniqueItems=True, items={"type": "string", "minLength": 1}),
            "audio_path_prefix": field("Audio path prefix", "Keep rows under this directory and remove the prefix before looking up audio, such as crowd. Empty keeps all paths.", default=""),
            "audio_column": field("Audio field", "JSON field containing a relative audio path. Separate manifests use Checked corpus files as the audio root.", default="audio_filepath"),
            "text_column": field("Transcript field", "JSON field containing the human transcript.", default="text"),
            "speaker_column": field("Speaker field", "Optional JSON speaker field. Empty preserves unknown speaker status.", default=""),
            "audio_suffix": field("Audio suffix", "Optional suffix for an upstream alternative encoding, such as .opus. Empty keeps the manifest path.", pattern="^$|^\\.[a-z0-9]+$", default=""),
            "source_name": field("Source name", "Distinct training source name used by mixture sampling.", pattern="^[a-zA-Z0-9_-]+$"),
            "version": field("Dataset version", "Stable name for this prepared immutable data version.", minLength=1),
            "language": field("Language", "Declared language of these training manifests.", pattern="^[a-z]{2,3}$", default="ru"),
            "max_train_hours": field("Maximum training hours", "Measured duration ceiling after decoding and exclusion. Actual retained duration is reported.", "number", exclusiveMinimum=0, default=200),
            "max_audio_seconds": field("Maximum clip duration", "Exclude longer recordings before training to keep memory use bounded.", "number", exclusiveMinimum=0, default=30),
            "sample_seed": field("Sample seed", "Repeat the same ordering from the same original manifests.", "integer", minimum=0, default=44)},
        ["manifest_files", "source_name", "version"], category="source", entrypoint=["python3", "-m", "executors.speech_manifest_training"]))
    manifest["operations"][-1]["resources"].update(min_disk_mb=65536, min_host_memory_mb=8192)
    manifest["operations"].append(operation("decoder", "Configure speech decoder",
        "Create a new immutable package for a bounded decoder comparison. Language blank offsets stay attached to the model. Configure after greedy calibration.",
        [{**model, "formats": ["gemma-audio-reader-v1"]},
         port("language_model", "model", "Word language model", "Checked train-only KenLM artifact for the same reader vocabulary.", formats=["kenlm-word-v2"], required=False)],
        [port("model", "model", "Configured reader", "Reader weights with explicit decoder settings.", formats=["gemma-audio-reader-v1"])], {
            "ctc_search": field("CTC search", "Greedy uses one path. Flashlight combines bounded CTC paths without an external language model.", enum=["greedy", "flashlight"], default="greedy"),
            "ctc_beam_size": field("Beam width", "Maximum paths retained at each frame.", "integer", minimum=1, maximum=128, default=16),
            "ctc_beam_tokens": field("Tokens per frame", "Maximum nonblank tokens retained per frame before the CPU beam decoder.", "integer", minimum=1, maximum=128, default=32),
            "ctc_lm_weight": field("Language model weight", "Combine word sequence scores with acoustic scores. Requires a connected language model and Flashlight. Other language hints keep greedy decoding.", "number", minimum=0, maximum=10, default=0),
            "ctc_beam_threshold": field("Beam score threshold", "Discard paths farther than this score from the best path.", "number", minimum=0, maximum=100, default=20)},
        category="calibrate", entrypoint=["python3", "-m", "speech_decoder"]))
    manifest["operations"].extend([
        operation("decoder_audit", "Inspect decoder alternatives",
            "Compare the normal transcript with bounded alternatives on development audio. The reference selects a diagnostic best match only; this result cannot accept a model for production.",
            [{**model, "formats": ["gemma-audio-reader-v1"]}, {**dataset, "splits": ["validation"]}],
            [port("report", "report", "Decoder diagnosis", "Word-weighted normal, beam and retained-oracle error rates. Missing alternatives do not prove an acoustic failure."),
             port("hypotheses", "dataset", "Retained alternatives", "Per-record text, decoder scores and exact diagnostic choices.", formats=["speech-decoder-hypotheses-v1"])], {
                "languages": field("Languages", "Inspect every development record in these languages. Empty selects all available languages; a missing requested language stops the check.", "array", maxItems=16, uniqueItems=True,
                    items={"type": "string", "pattern": "^[a-z]{2,3}$"}, default=[]),
                "n_best": field("Retained alternatives", "Maximum paths retained for a recording. At most the beam width. Long recordings use bounded scored combinations of audio chunks.", "integer", minimum=1, maximum=32, default=8),
                "ctc_beam_size": field("Beam width", "Maximum paths kept during each chunk search. Must be at least the retained alternative count.", "integer", minimum=1, maximum=128, default=8),
                "ctc_beam_tokens": field("Tokens per frame", "Maximum nonblank tokens kept per frame before the CPU beam search. The audio model still runs on CUDA.", "integer", minimum=1, maximum=128, default=32),
                "ctc_beam_threshold": field("Beam score threshold", "Discard paths farther than this score from the best path.", "number", minimum=0, maximum=100, default=20)},
            category="evaluate", gpu=True, entrypoint=["python3", "-m", "speech_decoder_audit"]),
        operation("teacher_audit", "Inspect teacher targets", "Compare training-only teacher text with human labels. Report exact agreement, conflicts and whole phrases excluded by the reader dictionary. This CPU check does not change labels or training weights.",
            [{**dataset, "splits": ["train"]},
             port("teacher_targets", "dataset", "Teacher text targets", "Complete train-only targets for this exact dataset.", formats=["speech-teacher-targets-v1"]),
             {**model, "formats": ["gemma-audio-reader-v1"]}],
            [port("report", "report", "Teacher coverage", "Coverage and agreement by language and source. Agreement is not proof of transcript correctness.")],
            category="evaluate", entrypoint=["python3", "-m", "speech_teacher_audit"]),
        operation("error_audit", "Inspect speech errors", "Group complete development predictions by language, source and duration. Keep scoring and transcripts unchanged; show word confusions and missing speaker identities.",
            [port("predictions", "dataset", "Development predictions", "Checked per-record development results.", formats=["speech-predictions-v1"]),
             port("training_dataset", "dataset", "Training word coverage", "Optional training-source text. Group development reference errors by word frequency without model inference or a scoring change.", formats=["naim-speech-dataset-v1", "naim-speech-mixture-v1"], splits=["train"], required=False)],
            [port("report", "report", "Error analysis", "Measured edits, unknown words and grouped WER.")], category="evaluate", entrypoint=["python3", "-m", "speech_error_audit"]),
        operation("teacher", "Run a speech teacher", "Measure a local teacher on complete development audio, or produce text targets from training audio. Source downloads are separate graph actions.",
            [port("model", "model", "Local teacher", "Checked upstream checkpoint; no model download during inference."), dataset],
            [port("targets", "dataset", "Training targets", "PCM-bound text targets; produced only for train.", formats=["speech-teacher-targets-v1"], required=False),
             port("report", "report", "Teacher report", "Complete coverage and measured quality for development, or training target counts.")], {
                "teacher_backend": field("Teacher framework", "Use the installed upstream GigaAM or Whisper implementation.", enum=["gigaam", "whisper"], default="gigaam"),
                "teacher_model_name": field("GigaAM model name", "Name of the checked local checkpoint, for example v3_rnnt. Ignored for Whisper.", default="v3_rnnt"),
                "languages": field("Teacher languages", "Select languages supported by this teacher. GigaAM v1 to v3 use ru.", "array", minItems=1, uniqueItems=True, items={"type": "string", "pattern": "^[a-z]{2,3}$"}, default=["ru"]),
                "split": field("Teacher partition", "Validation measures quality; train creates targets. Final test data cannot supply targets.", enum=["train", "validation"], default="validation")},
            category="evaluate", gpu=True, entrypoint=["python3", "-m", "speech_teacher"]),
        operation("language_model", "Build a word language model", "Train KenLM only from the selected language's training transcripts. Bind the result to the saved reader dictionary.",
            [dataset, {**model, "formats": ["gemma-audio-reader-v1"]}],
            [port("model", "model", "KenLM word model", "Native binary model with training provenance and vocabulary checksum.", formats=["kenlm-word-v2"])], {
                "language": field("Language", "Training transcript language. This model is used only with this explicit inference hint.", pattern="^[a-z]{2,3}$", default="ru"),
                "order": field("N-gram order", "Maximum number of words in each sequence context.", "integer", minimum=2, maximum=4, default=3)},
            entrypoint=["python3", "-m", "speech_language_model"])
    ])
    next(item for item in manifest["operations"] if item["id"] == "decoder_audit")["resources"].update(
        min_gpu_memory_mb=8192, min_host_memory_mb=8192, min_disk_mb=4096)
    manifest["operations"].append(operation("benchmark", "Compare speech speed",
        "Run alternating warmed baseline/candidate pairs on one GPU. Time the full PCM path without cached features. This report can be connected to model acceptance.",
        [{**model, "formats": ["gemma-audio-reader-v1"]},
         port("baseline", "model", "Starting reader", "The immutable model used for the speed reference.", formats=["gemma-audio-reader-v1"]), {**dataset, "splits": ["validation"]}],
        [port("report", "report", "Paired speed check", "Median RTF ratio and median pair p95-latency ratio; candidate divided by baseline.")], {
            "split": field("Timing split", "Use development audio for all candidate speed decisions. Final test data stays closed.", enum=["validation"], default="validation"),
            "sample_count": field("Maximum recordings", "A deterministic balanced sample across available languages.", "integer", minimum=2, maximum=1000, default=200),
            "repeats": field("Paired repetitions", "Alternate execution order to reduce warmup and order effects.", "integer", minimum=3, maximum=9, default=5)},
        category="evaluate", gpu=True, entrypoint=["python3", "-m", "speech_performance"]))
    manifest["operations"][-1]["resources"].update(min_disk_mb=4096, min_host_memory_mb=8192, min_gpu_memory_mb=8192)
    manifest["operations"].extend([
        operation("confirmation", "Build independent speech check",
            "Create a final test from new recordings. Exclude all prior training and evaluation data. Use this output only after model selection.",
            [port("candidates", "dataset", "New test sources", "Prepared speech sources with test recordings.", multiple=True, formats=["naim-speech-dataset-v1"]),
             port("exclude", "dataset", "Prior data", "Connect every prior training, development, test and regression dataset, including previous independent checks.", multiple=True, formats=["naim-speech-dataset-v1", "naim-speech-mixture-v1"])],
            [port("dataset", "dataset", "Independent final test", "Test records only. The report shows exclusions and missing speaker identities.", formats=["naim-speech-mixture-v1"])], {
                "version": field("Dataset version", "Name for this independent final test.", minLength=1),
                "languages": field("Languages", "Require enough new recordings for each listed language.", "array", minItems=1, maxItems=16, uniqueItems=True, items={"type": "string", "minLength": 2, "maxLength": 16}),
                "min_recordings_per_language": field("Minimum recordings per language", "Stop preparation when overlap removal leaves fewer recordings than this. Connect more new data to continue.", "integer", minimum=1, maximum=1000000, default=1000),
                "max_recordings_per_language": field("Maximum recordings per language", "Keep at most this many recordings for each language. The sample seed makes the selection repeatable.", "integer", minimum=1, maximum=1000000, default=2000),
                "max_recordings_per_speaker": field("Recordings per known speaker", "Limit recordings for each known speaker. Missing speaker identities remain unverified.", "integer", minimum=1, maximum=1000000, default=20),
                "sample_seed": field("Sample seed", "Repeat the same selection from the same source versions.", "integer", minimum=0, default=42)},
            ["version", "languages", "min_recordings_per_language", "max_recordings_per_language", "max_recordings_per_speaker", "sample_seed"],
            category="source", entrypoint=["python3", "-m", "executors.speech_inputs"]),
        operation("augment", "Add speech training data",
            "Add checked training-only sources with explicit sampling weights. Keep all existing development, test and regression partitions and the vocabulary. Exclude overlap and duplicate training audio.",
            [port("training", "dataset", "Protected base dataset", "Existing training and protected evaluation data.", formats=["naim-speech-dataset-v1", "naim-speech-mixture-v1"]),
             port("additions", "dataset", "Additional training sources", "Distinct named training-only speech sources.", multiple=True, formats=["naim-speech-dataset-v1"])],
            [port("dataset", "dataset", "Expanded protected speech mixture", "Existing checks and vocabulary with additional training rows.", formats=["naim-speech-mixture-v1"])], {
                "version": field("Dataset version", "Name for this expanded dataset version.", minLength=1),
                "sampling_weights": field("Additional source weights", "Positive weights keyed by each connected source name. Existing weights stay fixed. A new version of an existing source gets a checksum suffix in the reported mixture name; old training rows stay present.", "object", minProperties=1, maxProperties=32, additionalProperties={"type": "number", "exclusiveMinimum": 0})},
            ["version", "sampling_weights"], entrypoint=["python3", "-m", "executors.speech_inputs"]),
        operation("diagnose", "Inspect speech vocabulary errors",
            "Measure unknown reference words and their share of word errors on development data. A graph condition can use the declared thresholds to enable a subword trial.",
            [port("report", "report", "Development speech check", "A complete word-reader evaluation with per-source error counts.")],
            [port("report", "report", "Vocabulary diagnosis", "The trigger ratio reaches one when either declared threshold is met.")], {
                "language": field("Language", "Language code to inspect.", minLength=2, maxLength=16),
                "oov_word_threshold": field("Unknown word fraction", "Enable the alternative head when this share of reference words is outside the dictionary.", "number", exclusiveMinimum=0, maximum=1, default=.05),
                "oov_error_threshold": field("Unknown word error share", "Enable the alternative head when this share of word errors concerns unknown reference words.", "number", exclusiveMinimum=0, maximum=1, default=.3)}, ["language"],
            category="evaluate", entrypoint=["python3", "-m", "speech_quality"]),
        operation("compose", "Combine speech training and checks",
            "Keep the training vocabulary, add independent development audio and reserve the new test set. Exclude training overlap; keep the former test as regression-test.",
            [port("training", "dataset", "Training source", "Checked speech data, including a mixture.", formats=["naim-speech-dataset-v1", "naim-speech-mixture-v1"]),
             port("checks", "dataset", "Independent checks", "New validation and test data. Its training rows are not used.", formats=["naim-speech-dataset-v1"])],
            [port("dataset", "dataset", "Protected speech mixture", "Typed source dependencies, unchanged vocabulary and independent final test.", formats=["naim-speech-mixture-v1"])],
            entrypoint=["python3", "-m", "executors.speech_inputs"]),
        operation("bind_features", "Bind reusable speech features",
            "Verify full recording coverage and encoder compatibility before binding old and new caches to a prepared dataset. Feature payloads are not copied.",
            [dataset, port("caches", "cache", "Acoustic caches", "Complete checked caches with identical audio encoder, configuration and feature layer.", multiple=True, formats=["gemma-audio-features-v1"])],
            [port("features", "cache", "Checked feature set", "Dependencies retain the exact source caches and target dataset.", formats=["gemma-audio-feature-set-v1"])],
            {"source_config_documents": field("Source configuration proofs",
                "Advanced: add the exact source configuration JSON for caches made before and after encoder export. Checksums must match the caches, and audio settings must agree. New caches record this identity automatically.",
                "array", items={"type": "string", "maxLength": 65536}, maxItems=32, default=[])},
            entrypoint=["python3", "-m", "executors.speech_inputs"])
    ])
    manifest["operations"].append(operation("word_dictionary", "Extend reader dictionary",
        "Add missing words from training text. Keep existing word IDs and the original speech dataset. No audio or model tensor is read.",
        [{**model, "formats": ["gemma-audio-reader-v1"]}, {**dataset, "splits": ["train"]}],
        [port("dictionary", "dataset", "New word dictionary", "Checked words for the exact reader and training dataset.", formats=["speech-word-dictionary-v1"]),
         port("report", "report", "Word coverage", "Training word counts before and after the extension. This is not a recognition quality check.")],
        {"max_new_words": field("Maximum new words", "Add the most frequent missing training words first. A smaller limit can leave unknown targets. Development and test words are not read.",
                                "integer", minimum=1, maximum=1000000, default=50000)},
        category="prepare", entrypoint=["python3", "-m", "speech_word_dictionary"]))
    manifest["operations"][-1]["resources"]["disk_usage"].update(input_multiplier=0, model_multiplier=0)
    manifest["operations"].append(operation("teacher_features", "Extract acoustic teacher features",
        "Save frozen GigaAM encoder representations within the allocated Peak workspace space. Increase that space for a larger cache. No text decoding, label replacement or held-out data is used.",
        [port("model", "model", "Local GigaAM teacher", "A complete checked local GigaAM CTC or RNNT checkpoint."),
         {**dataset, "splits": ["train"]}],
        [port("features", "cache", "Acoustic teacher features", "Indexed frame shards with exact training audio and teacher identities.", formats=["speech-teacher-features-v1"]),
         port("report", "report", "Feature coverage", "Completed training coverage only; not a recognition quality result.")],
        {"teacher_model_name": field("GigaAM model name", "Name of the connected local checkpoint. The operation never downloads teacher weights.", pattern="^v[123]_(ctc|rnnt)$", default="v3_rnnt"),
         "languages": field("Training languages", "Extract every training recording in these languages. A missing language stops the action. Development and final-test records are not read.",
                            "array", minItems=1, uniqueItems=True, items={"type": "string", "pattern": "^[a-z]{2,3}$"})},
        ["languages"], category="prepare", gpu=True, entrypoint=["python3", "-m", "speech_teacher_features"]))
    next(item for item in manifest["operations"] if item["id"] == "teacher_features")["resources"].update(
        min_gpu_memory_mb=8192, min_host_memory_mb=8192, min_disk_mb=65536,
        disk_usage={"temporary_bytes": 64 * 1024 ** 3, "input_multiplier": 0, "model_multiplier": 0,
                    "checkpoint_copies": 0, "complete": False})
    next(item for item in manifest["operations"] if item["id"] == "confirmation")["resources"].update(min_disk_mb=32768, min_host_memory_mb=8192)
    for item in manifest["operations"]:
        if item["id"] in {"teacher_audit", "error_audit"}:
            item["resources"]["min_host_memory_mb"] = 4096
    # Binding writes one small feature-set document. Cache and dataset payloads
    # stay in their checked dependencies; missing input space is planned apart.
    next(item for item in manifest["operations"] if item["id"] == "bind_features")["resources"]["disk_usage"].update(
        input_multiplier=0, model_multiplier=0, checkpoint_copies=0, complete=True)
    return manifest

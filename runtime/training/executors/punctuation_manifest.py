"""Typed punctuation operations with explicit split and device requirements."""
from executors.core_manifest import field, operation, port
from punctuation_workflow import DATA_FORMAT, FORMAT


def operations():
    source = {"type": "object", "additionalProperties": False, "required": ["name", "repo_id", "revision", "text_column", "partitions"], "properties": {
        "name": field("Source name", "Unique name used in the source and group identities.", pattern="^[a-zA-Z0-9_-]+$"),
        "repo_id": field("Dataset repository", "Public Hugging Face dataset repository."),
        "revision": field("Pinned dataset revision", "Full immutable commit for record files.", pattern="^[0-9a-f]{40}$"),
        "source_card_revision": field("Dataset card revision", "Revision containing the source card, if separate from Parquet files.", pattern="^[0-9a-f]{40}$"),
        "text_column": field("Original text column", "Text with original punctuation and case. Normalized ASR text is not valid gold data."),
        "language": field("Fixed language", "Language when the source has no language column.", minLength=1),
        "language_column": field("Language column", "Optional source language field.", minLength=1),
        "group_column": field("Conversation or speaker group", "Keep related records in one split. Empty uses the pinned file and row identity."),
        "equals": field("Source row filters", "Exact source field values required for each retained record.", "object", additionalProperties={"type": ["string", "boolean", "number"]}, default={}),
        "validation_fraction": field("Development share of training groups", "Reserve this share of original training groups for selection. Official held-out records stay separate.", "number", minimum=0, maximum=.5, default=0),
        "partitions": field("Source files and output splits", "Match Parquet path prefixes to train, validation or test.", "array", minItems=1, items={"type": "object", "required": ["prefix", "split"], "additionalProperties": False, "properties": {
            "prefix": {"type": "string", "minLength": 1}, "split": {"type": "string", "enum": ["train", "validation", "test"]}}})},
        "anyOf": [{"required": ["language"]}, {"required": ["language_column"]}]}
    entry = ["python3", "-m", "executors.punctuation"]
    model = port("model", "model", "Punctuation model", "Fixed vectors and a vocabulary-bound punctuation head.", formats=[FORMAT])
    dataset = port("dataset", "dataset", "Punctuation text", "Checked original text with disjoint train, validation and test splits.", formats=[DATA_FORMAT], splits=["train", "validation", "test"])
    data = operation("punctuation_data", "Prepare punctuation text", "Read original text columns without audio payloads. Keep conversations and held-out text separate.", [], [dataset], {
        "sources": field("Pinned text sources", "Original source columns, group rules and official splits.", "array", items=source, minItems=1, maxItems=16),
        "languages": field("Languages", "Require each selected language in every final split.", "array", items={"type": "string", "minLength": 1}, minItems=1, uniqueItems=True),
        "min_words": field("Minimum training words", "Exclude shorter training records. Evaluation lengths are unchanged.", "integer", minimum=1, default=3),
        "max_words": field("Maximum training words", "Exclude longer training records. Evaluation retains complete accepted text.", "integer", minimum=1, default=192),
        "exclude_markup": field("Exclude code and links", "Exclude code blocks and URLs from all selected text splits and report the counts.", "boolean", default=True)}, ["sources", "languages"], entrypoint=entry)
    transfer = operation("punctuation_transfer", "Transfer fixed-vector punctuation", "Verify every old word ID and fixed vector before rebinding an unchanged head.", [
        port("reader", "model", "Target reader", "Reader containing the complete target words and vectors.", formats=["gemma-audio-reader-v1"]),
        port("reference", "model", "Original punctuation source", "Original reader with a valid head and its matching vocabulary.", formats=["gemma-audio-reader-v1"])], [model], entrypoint=entry)
    train = operation("punctuation_train", "Adapt punctuation and case", "Continue the transferred head. Balance languages and select checkpoints only on development text.", [model, dataset], [model], {
        "learning_rate": field("Learning rate", "Update size for the existing punctuation head.", "number", minimum=1e-8, maximum=.01, default=.00003),
        "batch_size": field("Training windows per batch", "Each window contains up to 96 words.", "integer", minimum=1, maximum=256, default=32),
        "epochs": field("Epoch limit", "Epoch ceiling when no explicit step limit is used.", "number", minimum=1, default=8),
        "max_steps": field("Optimizer step limit", "Maximum updates. This overrides epochs. Action time is a separate limit.", "integer", minimum=1, default=2000),
        "eval_steps": field("Development check interval", "Check both languages and retain the best balanced development score.", "integer", minimum=1, default=100),
        "question_weight": field("Question sampling weight", "Increase training samples with question marks without changing evaluation data.", "number", minimum=1, maximum=10, default=2),
        "seed": field("Random seed", "Reproduce language sampling and training.", "integer", default=42)}, category="train", gpu=True, entrypoint=entry)
    check = operation("punctuation_evaluate", "Check punctuation and case", "Load on CUDA and score complete selected text, with per-language class counts. This does not measure audio WER.", [model, dataset], [port("report", "report", "Punctuation results", "Per-language comma, period, question and case metrics.")], {
        "split": field("Evaluation split", "Use development for selection and test for final reporting.", enum=["validation", "test"], default="test")}, category="evaluate", gpu=True, entrypoint=entry)
    check["check_action"] = "evaluate"
    check["inputs"].append(port("baseline", "report", "Before-training results", "Complete results on the same text version and split, used only for reporting changes.", required=False))
    check["metrics"] = [{"key": "balanced_macro_f1", "label": "Balanced punctuation and case F1", "direction": "maximize", "unit": ""}]
    attach = operation("punctuation_attach", "Attach checked punctuation", "Create a new reader package with the selected head. Vocabulary and fixed vectors must match exactly.", [
        port("reader", "model", "Selected speech reader", "The retained reader weights. This operation does not train or change them.", formats=["gemma-audio-reader-v1"]), model],
        [port("model", "model", "Reader with punctuation", "Complete reader package with explicit punctuation provenance.", formats=["gemma-audio-reader-v1"])], entrypoint=entry)
    for item in [data, transfer, train, check, attach]: item["resources"].update(min_host_memory_mb=4096, min_disk_mb=4096)
    for item in [train, check]: item["resources"]["min_gpu_memory_mb"] = 4096
    return [data, transfer, train, check, attach]

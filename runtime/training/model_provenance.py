"""Retain training origins without making training data an inference dependency."""
from pathlib import Path

from progress import atomic_json
from training_checkpoint import input_references


def save_model_origin(value, path, family, model_format):
    root = Path(path).resolve(strict=True)
    output = Path(value["output_root"]).resolve()
    if not root.is_dir() or root == output or not root.is_relative_to(output):
        raise ValueError("export model provenance inside its training assignment")
    references, _ = input_references(value)
    checkpoint = value["inputs"].get("checkpoint")
    if checkpoint is not None:
        references.append({"key": "checkpoint", **{key: checkpoint[key] for key in ["kind", "format", "sha256"]}})
    atomic_json(root / "naim-model-origin.json", {"schema_version": 1,
        "family": family, "format": model_format, "operation": value["operation"],
        "runtime_image": value["resources"]["image"], "parameters": value["parameters"],
        "training_inputs": sorted(references, key=lambda item: item["key"])})

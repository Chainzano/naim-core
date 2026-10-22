"""Restore registered frozen-reader weights for calibration without training."""
import json
import os
import shutil
from pathlib import Path

from progress import atomic_json


def remove_incompatible_punctuation(root, progress=None):
    """Invalidate a vocabulary-bound auxiliary head in a derived package."""
    from speech_dataset import digest
    root = Path(root)
    config_path = root / "punctuation/config.json"
    if not config_path.is_file():
        return
    config = json.loads(config_path.read_text())
    current = digest(root / "words.json", progress=progress)
    previous = config["vocabulary_sha256"]
    if current == previous:
        return
    head = digest(root / "punctuation/head.safetensors", progress=progress)
    record = {"reason": "reader_vocabulary_changed", "requires_training": True,
              "source_vocabulary_sha256": previous, "reader_vocabulary_sha256": current,
              "source_head_sha256": head}
    atomic_json(root / "provenance/punctuation-invalidation.json", record)
    shutil.rmtree(root / "punctuation")
    if progress:
        progress.emit("events", phase="punctuation-invalidated", **record)


def copy_model_files(source, target, progress, link_frozen_encoder=False):
    source, target = Path(source), Path(target)
    def copy_file(original, destination):
        if progress.should_stop(): raise InterruptedError("checkpoint file copy stopped")
        relative = Path(original).relative_to(source)
        progress.emit("events", phase="copying-model-file", file=relative.as_posix())
        if link_frozen_encoder and relative.parts[0] == "audio_encoder":
            try:
                os.link(original, destination)
                return destination
            except OSError:
                pass
        return shutil.copy2(original, destination)
    shutil.copytree(source, target, dirs_exist_ok=True, copy_function=copy_file)
    remove_incompatible_punctuation(target, progress)


def restore(job, progress):
    from safetensors import safe_open
    from safetensors.torch import save_file
    from speech_dataset import digest

    config = job["training_config"]
    if config.get("gpu_ids"):
        raise ValueError("checkpoint file restoration must not allocate a GPU")
    base = Path(job["base_model_path"])
    checkpoint = Path(config["checkpoint_path"])
    if not checkpoint.is_file() or checkpoint.name != "model.safetensors":
        raise ValueError("the registered checkpoint weights are missing")
    if progress.should_stop():
        progress.report("stopped")
        return
    checksum = digest(checkpoint, progress=progress)
    artifact = Path(job["output_root"]) / "asr"

    copy_model_files(base, artifact, progress, config.get("link_frozen_encoder", False))
    # Ignore the frozen encoder stored in a full Trainer checkpoint. Reuse the
    # source package's verified encoder and require its complete reader schema.
    with safe_open(base / "reader.safetensors", framework="pt", device="cpu") as reference:
        expected = set(reference.keys())
        with safe_open(checkpoint, framework="pt", device="cpu") as source:
            actual = {key for key in source.keys() if not key.startswith("encoder.")}
            if actual != expected:
                raise ValueError("checkpoint reader tensors differ from the source package")
            state = {}
            for key in sorted(expected):
                before, after = reference.get_slice(key), source.get_slice(key)
                if before.get_shape() != after.get_shape() or before.get_dtype() != after.get_dtype():
                    raise ValueError("checkpoint reader tensor shape or dtype changed: " + key)
                state[key] = source.get_tensor(key)
            save_file(state, artifact / "reader.safetensors")
    if digest(checkpoint, progress=progress) != checksum:
        raise ValueError("checkpoint changed during restoration")
    settings = json.loads((artifact / "asr-config.json").read_text())
    settings["ctc_blank_logit_bias"] = 0
    settings.pop("ctc_blank_logit_bias_by_language", None)
    atomic_json(artifact / "asr-config.json", settings)
    origin = {"job_id": config["checkpoint_source_job_id"], "step": config["checkpoint_step"],
              "checkpoint_sha256": checksum, "requires_calibration": True}
    atomic_json(artifact / "provenance/model-selection.json", {"policy": "post_calibration", **origin})
    atomic_json(artifact / "provenance/checkpoint-restoration.json", origin)
    progress.report("completed", artifact_type="asr", artifact_path=str(artifact),
                    requires_calibration=True, source_checkpoint=origin,
                    frozen_parameters_unchanged=True)

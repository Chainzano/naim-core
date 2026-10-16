"""Restore registered frozen-reader weights for calibration without training."""
import json
import shutil
from pathlib import Path

from progress import atomic_json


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

    def copy_file(source, target):
        if progress.should_stop():
            raise InterruptedError("checkpoint restoration stopped")
        progress.emit("events", phase="restoring-checkpoint", file=Path(source).name)
        return shutil.copy2(source, target)

    shutil.copytree(base, artifact, dirs_exist_ok=True, copy_function=copy_file)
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
    atomic_json(artifact / "asr-config.json", settings)
    origin = {"job_id": config["checkpoint_source_job_id"], "step": config["checkpoint_step"],
              "checkpoint_sha256": checksum, "requires_calibration": True}
    atomic_json(artifact / "provenance/model-selection.json", {"policy": "post_calibration", **origin})
    atomic_json(artifact / "provenance/checkpoint-restoration.json", origin)
    progress.report("completed", artifact_type="asr", artifact_path=str(artifact),
                    requires_calibration=True, source_checkpoint=origin,
                    frozen_parameters_unchanged=True)

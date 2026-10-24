"""Bind complete native training state to checked input versions and settings."""
import json
from pathlib import Path

from artifact_transfer import verify
from executor_sdk import artifact
from progress import atomic_json
from checkpoint_catalog import write_catalog

FORMAT = "transformers-trainer-state-v2"
MARKER = "naim-training-state.json"


def save_before_rotation(trainer, native_save, complete):
    """Keep the previous recovery state until the new save is durable."""
    from transformers.trainer_utils import rotate_checkpoints
    limit = trainer.args.save_total_limit
    try:
        trainer.args.save_total_limit = None
        native_save()
        if trainer.args.world_size > 1:
            # Rank zero must not mark or rotate the checkpoint before every
            # worker has written its native random-state file.
            trainer.accelerator.wait_for_everyone()
    finally:
        trainer.args.save_total_limit = limit
    if trainer.args.should_save:
        complete()
        rotate_checkpoints(output_dir=trainer.args.output_dir, save_total_limit=limit,
                           best_model_checkpoint=trainer.state.best_model_checkpoint, use_mtime=True)


def input_references(value):
    references, bindings = [], {}
    def add(key, item):
        if isinstance(item, list):
            for index, child in enumerate(item): add(key + "." + str(index), child)
        elif isinstance(item, dict) and "path" in item:
            references.append({"key": key, "kind": item["kind"], "format": item.get("format", ""), "sha256": item["sha256"]})
            bindings[key] = item
    for key, item in sorted(value["inputs"].items()):
        if key != "checkpoint": add(key, item)
    return references, bindings


def context(value, framework):
    references, _ = input_references(value)
    return {"schema_version": 2, "framework": framework,
            "operation": value["operation"], "image": value["resources"]["image"],
            "gpu_count": len(value["resources"]["gpu_ids"]),
            "parameters": value["parameters"], "inputs": references}


def trainer_state(path, world_size=1, scaler_required=False):
    """Check completion files before declaring full Trainer recovery."""
    root = Path(path)
    required = ["trainer_state.json", "optimizer.pt", "scheduler.pt"]
    required += ["rng_state.pth"] if world_size == 1 else [f"rng_state_{rank}.pth" for rank in range(world_size)]
    if scaler_required: required.append("scaler.pt")
    missing = [name for name in required if not (root / name).is_file()]
    weights = ["model.safetensors", "model.safetensors.index.json", "pytorch_model.bin", "pytorch_model.bin.index.json",
               "adapter_model.safetensors", "adapter_model.bin"]
    if not any((root / name).is_file() for name in weights): missing.append("model or adapter weights")
    for name in ["model.safetensors.index.json", "pytorch_model.bin.index.json"]:
        if (root / name).is_file():
            index = json.loads((root / name).read_text())
            mapping = index.get("weight_map")
            if (not isinstance(mapping, dict) or not mapping or
                not all(isinstance(key, str) and isinstance(shard, str) for key, shard in mapping.items())):
                raise ValueError("checkpoint weight index needs named tensor shards")
            from artifact_transfer import safe_relative
            for shard in set(mapping.values()):
                path = root / safe_relative(shard)
                if not path.is_file() or path.is_symlink() or not path.resolve().is_relative_to(root.resolve()):
                    missing.append("weight shard " + str(shard))
    if any((root / name).is_file() for name in ["adapter_model.safetensors", "adapter_model.bin"]):
        if not (root / "adapter_config.json").is_file(): missing.append("adapter_config.json")
    if missing:
        raise ValueError("checkpoint has no complete training state: " + ", ".join(missing))
    state = json.loads((root / "trainer_state.json").read_text())
    step = state.get("global_step")
    if not isinstance(step, int) or isinstance(step, bool) or step < 1:
        raise ValueError("checkpoint must contain a completed optimizer step")
    return step


def capture_checkpoint(value, path, framework, artifact_format, step, restores, **state):
    root = Path(path).resolve(strict=True)
    output = Path(value["output_root"]).resolve()
    if root == output or not root.is_relative_to(output):
        raise ValueError("save checkpoints inside their training assignment")
    if not isinstance(step, int) or isinstance(step, bool) or step < 1:
        raise ValueError("checkpoint must contain completed training work")
    saved_context = context(value, framework)
    atomic_json(root / MARKER, {"context": saved_context, "step": step,
        "restores": restores, "mode": "full_state", **state})
    catalog = Path(value["output_root"]) / "checkpoint-catalog.json"
    if catalog.is_file():
        saved = json.loads(catalog.read_text())
        if Path(saved["path"]).resolve() == root:
            write_catalog(value, {key: item for key, item in saved.items() if key != "file_state"})
    references, bindings = input_references(value)
    result = artifact("checkpoint", root, format=artifact_format, dependencies=references,
        framework=framework, step=step, recovery_mode="full_state", recovery_context=saved_context)
    if bindings: result["dependency_bindings"] = bindings
    return result


def capture_trainer(value, path, framework, scaler_required=False, artifact_format=FORMAT):
    step = trainer_state(path, len(value["resources"]["gpu_ids"]), scaler_required)
    restores = ["weights", "optimizer", "scheduler", "random_state", "data_order", "global_step"]
    if scaler_required: restores.append("scaler")
    return capture_checkpoint(value, path, framework, artifact_format, step, restores,
                              scaler_required=scaler_required)


class TrainerCheckpoint:
    """Use native Trainer save/load. Measure a saved checkpoint once at export."""
    def __init__(self, value, framework, artifact_format=FORMAT):
        self.value, self.framework, self.artifact_format = value, framework, artifact_format
        self.catalog = Path(value["output_root"]) / "checkpoint-catalog.json"
        self.resume_path = resume_trainer(value, framework, artifact_format)

    def mark(self, path, scaler_required=False):
        root = Path(path).resolve(strict=True)
        output = Path(self.value["output_root"]).resolve()
        if root == output or not root.is_relative_to(output):
            raise ValueError("save native checkpoints inside their assignment")
        step = trainer_state(root, len(self.value["resources"]["gpu_ids"]), scaler_required)
        marker = {"context": context(self.value, self.framework), "step": step,
                  "scaler_required": scaler_required, "mode": "full_state",
                  "restores": ["weights", "optimizer", "scheduler", "random_state", "data_order", "global_step"] +
                              (["scaler"] if scaler_required else [])}
        atomic_json(root / MARKER, marker)
        write_catalog(self.value, {"schema_version": 2, "framework": self.framework, "format": self.artifact_format,
            "path": str(root), "step": step, "scaler_required": scaler_required})

    def callback(self):
        from transformers import TrainerCallback
        recovery = self
        class Callback(TrainerCallback):
            def on_save(self, args, state, control, **kwargs):
                if state.is_world_process_zero:
                    root = Path(args.output_dir) / ("checkpoint-" + str(state.global_step))
                    recovery.mark(root, bool(getattr(args, "fp16", False)))
                return control
        return Callback()

    def output(self, trainer):
        if trainer.state.global_step < 1: return None
        if not self.catalog.is_file():
            if trainer.args.load_best_model_at_end:
                raise ValueError("no complete native checkpoint was saved before best-model selection")
            trainer._save_checkpoint(trainer.model, trial=None)
            self.mark(Path(trainer.args.output_dir) / ("checkpoint-" + str(trainer.state.global_step)),
                      getattr(getattr(trainer.accelerator, "scaler", None), "is_enabled", lambda: False)())
        catalog = json.loads(self.catalog.read_text())
        return capture_trainer(self.value, catalog["path"], self.framework, catalog["scaler_required"], self.artifact_format)


def checked_checkpoint(value, framework, artifact_format):
    selected = value["inputs"].get("checkpoint")
    if selected is None: return None
    if selected.get("kind") != "checkpoint" or selected.get("format") != artifact_format:
        raise ValueError("connect a complete native training checkpoint")
    verify(selected)
    root = Path(selected["path"])
    marker = json.loads((root / MARKER).read_text())
    expected = context(value, framework)
    saved = marker["context"]
    if saved != expected:
        changed = [key for key in sorted(set(saved) | set(expected)) if saved.get(key) != expected.get(key)]
        raise ValueError("full-state recovery needs the original " + ", ".join(changed) +
                         ". To start fresh optimization, connect an exported model instead.")
    step = marker.get("step")
    if (marker.get("mode") != "full_state" or selected.get("recovery_mode") != "full_state" or
        not isinstance(step, int) or isinstance(step, bool) or step < 1 or selected.get("step") != step):
        raise ValueError("checkpoint state differs from its checked recovery marker")
    return root


def resume_trainer(value, framework, artifact_format=FORMAT):
    root = checked_checkpoint(value, framework, artifact_format)
    if root is None: return None
    marker = json.loads((root / MARKER).read_text())
    step = trainer_state(root, len(value["resources"]["gpu_ids"]), marker["scaler_required"])
    if marker["step"] != step:
        raise ValueError("checkpoint state differs from its checked recovery marker")
    return str(root)

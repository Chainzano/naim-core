"""Complete native Accelerate state for the pinned diffusion entrypoints."""
import json
from pathlib import Path
import shutil

from executor_sdk import request, stopped
from progress import atomic_json
from checkpoint_catalog import write_catalog
from training_checkpoint import MARKER, capture_checkpoint, checked_checkpoint, context

FORMAT = "accelerate-diffusion-state-v2"
FRAMEWORK = "diffusers-accelerate"


def check_files(root, scaler_required):
    names = ["optimizer.bin", "scheduler.bin", "dl_state_dict.bin", "random_states_0.pkl", "data-position.json"]
    if scaler_required: names.append("scaler.pt")
    missing = [name for name in names if not (root / name).is_file()]
    if (root / "unet").is_dir():
        if not (root / "unet/config.json").is_file(): missing.append("unet/config.json")
        weights = list((root / "unet").glob("*.safetensors"))
        for index in (root / "unet").glob("*.safetensors.index.json"):
            from artifact_transfer import safe_relative
            mapping = json.loads(index.read_text()).get("weight_map")
            if not isinstance(mapping, dict) or not mapping:
                raise ValueError("native diffusion weight index needs named shards")
            for shard in mapping.values():
                path = root / "unet" / safe_relative(shard)
                if not path.is_file() or not path.resolve().is_relative_to((root / "unet").resolve()):
                    missing.append("UNet weight shard " + str(shard))
    else:
        weights = list(root.glob("pytorch_lora_weights.safetensors"))
    if not weights: missing.append("native model or adapter weights")
    if missing: raise ValueError("incomplete native diffusion state: " + ", ".join(missing))


class AccelerateCheckpoint:
    def __init__(self, value):
        self.value = value
        self.root = Path(value["output_root"])
        self.catalog = self.root / "checkpoint-catalog.json"
        self.selected = checked_checkpoint(value, FRAMEWORK, FORMAT)
        if len(value["resources"]["gpu_ids"]) != 1:
            raise ValueError("native diffusion recovery currently requires one GPU")

    @classmethod
    def from_request(cls): return cls(request())

    @staticmethod
    def loader_configuration():
        from accelerate import DataLoaderConfiguration
        return DataLoaderConfiguration(use_stateful_dataloader=True)

    def stage(self, destination):
        if self.selected is None: return None
        marker = json.loads((self.selected / MARKER).read_text())
        check_files(self.selected, marker["scaler_required"])
        if marker["step"] >= self.value["parameters"]["max_steps"]:
            raise ValueError("this checkpoint has already reached the configured update limit")
        target = Path(destination) / ("checkpoint-" + str(marker["step"]))
        shutil.copytree(self.selected, target)
        return str(target)

    def mark(self, path, accelerator, loader, epoch, step):
        if accelerator.num_processes != 1 or loader.num_workers != 0 or not loader.use_stateful_dataloader:
            raise ValueError("complete diffusion recovery needs one GPU and a stateful single-threaded loader")
        root = Path(path).resolve(strict=True)
        if root == self.root.resolve() or not root.is_relative_to(self.root.resolve()):
            raise ValueError("save native diffusion state inside its assignment")
        scaler_required = accelerator.scaler is not None
        atomic_json(root / "data-position.json", {"schema_version": 1, "step": step,
            "next_epoch": epoch + int(loader.end_of_dataloader)})
        check_files(root, scaler_required)
        atomic_json(root / MARKER, {"context": context(self.value, FRAMEWORK), "step": step,
            "mode": "full_state", "scaler_required": scaler_required,
            "restores": ["weights", "optimizer", "scheduler", "random_state", "data_order", "global_step"] +
                        (["scaler"] if scaler_required else [])})
        write_catalog(self.value, {"schema_version": 2, "framework": FRAMEWORK, "format": FORMAT,
            "path": str(root), "step": step, "scaler_required": scaler_required})

    @staticmethod
    def restore_position(path, loader):
        import random
        import numpy as np
        import torch
        root = Path(path)
        position = json.loads((root / "data-position.json").read_text())
        marker = json.loads((root / MARKER).read_text())
        if (position.get("schema_version") != 1 or position.get("step") != marker["step"] or
            type(position.get("next_epoch")) is not int or position["next_epoch"] < 0):
            raise ValueError("native diffusion data position differs from its completed update")
        loader.set_epoch(position["next_epoch"])
        # Accelerate logs and ignores RNG load failures. Complete recovery must fail.
        state = torch.load(root / "random_states_0.pkl", map_location="cpu", weights_only=False)
        random.setstate(state["random_state"])
        np.random.set_state(state["numpy_random_seed"])
        torch.set_rng_state(state["torch_manual_seed"])
        torch.cuda.set_rng_state_all(state["torch_cuda_manual_seed"])
        return position["next_epoch"]

    def output(self):
        if not self.catalog.is_file(): return None
        saved = json.loads(self.catalog.read_text())
        check_files(Path(saved["path"]), saved["scaler_required"])
        return capture_checkpoint(self.value, saved["path"], FRAMEWORK, FORMAT, saved["step"],
            ["weights", "optimizer", "scheduler", "random_state", "data_order", "global_step"] +
            (["scaler"] if saved["scaler_required"] else []), scaler_required=saved["scaler_required"])


def should_save(step, args):
    return step % args.checkpointing_steps == 0 or step >= args.max_train_steps or stopped()

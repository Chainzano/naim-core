"""Check complete-state contracts without model computation."""
import copy
import json
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import patch

from executor_sdk import artifact
from training_checkpoint import FORMAT, TrainerCheckpoint, capture_trainer, resume_trainer, trainer_state, save_before_rotation


def native_files(root, step=3):
    root.mkdir(parents=True)
    (root / "trainer_state.json").write_text(json.dumps({"global_step": step, "max_steps": 10, "epoch": .5}))
    for name in ["model.safetensors", "optimizer.pt", "scheduler.pt", "rng_state.pth"]:
        (root / name).write_bytes(b"protocol-fixture")


class TrainingCheckpointTests(unittest.TestCase):
    def test_rotation_waits_for_durable_state_and_retains_previous_on_failure(self):
        calls = []
        trainer = SimpleNamespace(args=SimpleNamespace(save_total_limit=2, should_save=True, output_dir="native", world_size=1),
                                  state=SimpleNamespace(best_model_checkpoint="native/checkpoint-1"))
        def native_save():
            self.assertIsNone(trainer.args.save_total_limit)
            calls.append("native")
        def complete():
            self.assertEqual(trainer.args.save_total_limit, 2)
            calls.append("durable")
        # Exercise the save/rotation boundary without importing any model runtime.
        utilities = SimpleNamespace(rotate_checkpoints=lambda **kw: calls.append(("rotate", kw)))
        with patch.dict("sys.modules", {"transformers.trainer_utils": utilities}):
            save_before_rotation(trainer, native_save, complete)
            self.assertEqual(calls[:2], ["native", "durable"])
            self.assertEqual(calls[2], ("rotate", {"output_dir": "native", "save_total_limit": 2,
                             "best_model_checkpoint": "native/checkpoint-1", "use_mtime": True}))
            calls.clear()
            def interrupted(): raise InterruptedError("checkpoint sync interrupted")
            with self.assertRaises(InterruptedError): save_before_rotation(trainer, native_save, interrupted)
            self.assertEqual(calls, ["native"])
            self.assertEqual(trainer.args.save_total_limit, 2)
            def failed_save(): raise OSError("native save failed")
            with self.assertRaises(OSError): save_before_rotation(trainer, failed_save, complete)
            self.assertEqual(trainer.args.save_total_limit, 2)

    def value(self, root):
        base = root / "base"; base.mkdir()
        (base / "config.json").write_text('{}')
        data = root / "data"; data.mkdir()
        (data / "train.jsonl").write_text('{}\n')
        output = root / "training"; output.mkdir()
        return {"operation": "train", "output_root": str(output),
                "parameters": {"max_steps": 10, "seed": 42},
                "resources": {"image": "example.invalid/hf@sha256:" + "a" * 64, "gpu_ids": ["0"]},
                "inputs": {"model": artifact("model", base), "dataset": artifact("dataset", data)}}

    def test_full_state_keeps_native_files_and_rejects_changed_context(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve(); value = self.value(root)
            native = Path(value["output_root"]) / "checkpoints/checkpoint-3"; native_files(native)
            saved = capture_trainer(value, native, "fixture-trainer")
            self.assertEqual(saved["step"], 3)
            self.assertEqual({entry["key"] for entry in saved["dependencies"]}, {"model", "dataset"})
            resumed = copy.deepcopy(value); resumed["output_root"] = str(root / "next")
            resumed["inputs"]["checkpoint"] = saved
            self.assertEqual(resume_trainer(resumed, "fixture-trainer"), str(native))
            for field in ["image", "parameters", "dataset"]:
                changed = copy.deepcopy(resumed)
                if field == "image": changed["resources"]["image"] = "different"
                elif field == "parameters": changed["parameters"]["max_steps"] = 11
                else: changed["inputs"]["dataset"]["sha256"] = "b" * 64
                with self.assertRaisesRegex(ValueError, "original"):
                    resume_trainer(changed, "fixture-trainer")
            (native / "optimizer.pt").write_bytes(b"modified")
            with self.assertRaisesRegex(ValueError, "checksum mismatch|size changed"):
                resume_trainer(resumed, "fixture-trainer")

    def test_weights_only_and_partial_native_saves_are_not_full_state(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve(); value = self.value(root)
            native = Path(value["output_root"]) / "checkpoints/checkpoint-3"; native_files(native)
            (native / "optimizer.pt").unlink()
            with self.assertRaisesRegex(ValueError, "optimizer.pt"):
                capture_trainer(value, native, "fixture")
            native_files_path = native / "optimizer.pt"; native_files_path.write_bytes(b"state")
            with self.assertRaisesRegex(ValueError, "scaler.pt"):
                trainer_state(native, scaler_required=True)
            (native / "trainer_state.json").write_text('{"global_step":0}')
            with self.assertRaisesRegex(ValueError, "completed optimizer step"):
                capture_trainer(value, native, "fixture")

    def test_missing_shards_and_adapter_settings_are_not_complete_checkpoints(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            native_files(root / "checkpoint")
            native = root / "checkpoint"
            (native / "model.safetensors").unlink()
            index = native / "model.safetensors.index.json"
            index.write_text(json.dumps({"weight_map": {"tensor": "part.safetensors"}}))
            with self.assertRaisesRegex(ValueError, "weight shard"): trainer_state(native)
            (native / "part.safetensors").write_bytes(b"shard")
            self.assertEqual(trainer_state(native), 3)
            index.write_text(json.dumps({"weight_map": {"tensor": "../part.safetensors"}}))
            with self.assertRaises(ValueError): trainer_state(native)
            index.unlink()
            (native / "adapter_model.safetensors").write_bytes(b"adapter")
            with self.assertRaisesRegex(ValueError, "adapter_config.json"): trainer_state(native)
            (native / "adapter_config.json").write_text('{}')
            self.assertEqual(trainer_state(native), 3)

    def test_final_export_saves_native_state_once_and_records_its_step(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve(); value = self.value(root)
            recovery = TrainerCheckpoint(value, "fixture")
            calls = []
            native = Path(value["output_root"]) / "checkpoints/checkpoint-3"
            trainer = SimpleNamespace(state=SimpleNamespace(global_step=3), model=object(),
                args=SimpleNamespace(output_dir=str(native.parent), load_best_model_at_end=False),
                accelerator=SimpleNamespace(scaler=None))
            def save(*args, **kwargs): calls.append(True); native_files(native)
            trainer._save_checkpoint = save
            selected = recovery.output(trainer)
            self.assertEqual(len(calls), 1)
            self.assertEqual(selected["format"], FORMAT)
            self.assertEqual(json.loads(recovery.catalog.read_text())["step"], 3)
            self.assertEqual(recovery.output(trainer)["sha256"], selected["sha256"])
            self.assertEqual(len(calls), 1)


if __name__ == "__main__": unittest.main()

"""Check data continuation and checkpoint contracts without model computation."""
import copy
import importlib.util
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest

from accelerate_checkpoint import AccelerateCheckpoint, check_files
import training_checkpoint_tests as fixtures


class AccelerateCheckpointTests(unittest.TestCase):
    def test_partial_state_and_missing_scaler_are_not_complete(self):
        with tempfile.TemporaryDirectory() as temporary:
            value = fixtures.TrainingCheckpointTests().value(Path(temporary).resolve())
            recovery = AccelerateCheckpoint(value)
            native = Path(value["output_root"]) / "trained/checkpoint-3"
            native.mkdir(parents=True)
            for name in ["optimizer.bin", "scheduler.bin", "dl_state_dict.bin", "random_states_0.pkl",
                         "pytorch_lora_weights.safetensors"]:
                (native / name).write_bytes(b"native-state-fixture")
            accelerator = SimpleNamespace(num_processes=1, scaler=object())
            loader = SimpleNamespace(num_workers=0, use_stateful_dataloader=True, end_of_dataloader=False)
            with self.assertRaisesRegex(ValueError, "scaler.pt"):
                recovery.mark(native, accelerator, loader, 1, 3)
            self.assertFalse(recovery.catalog.exists())
            (native / "scaler.pt").write_bytes(b"scale")
            recovery.mark(native, accelerator, loader, 1, 3)
            saved = recovery.output()
            resumed = copy.deepcopy(value)
            resumed["output_root"] = str(Path(temporary) / "next")
            resumed["inputs"]["checkpoint"] = saved
            staged = Path(AccelerateCheckpoint(resumed).stage(Path(resumed["output_root"]) / "trained"))
            self.assertEqual(staged.name, "checkpoint-3")
            self.assertEqual((staged / "optimizer.bin").read_bytes(), (native / "optimizer.bin").read_bytes())
            (staged / "optimizer.bin").write_bytes(b"new-assignment")
            self.assertEqual((native / "optimizer.bin").read_bytes(), b"native-state-fixture")
            (native / "scheduler.bin").unlink()
            with self.assertRaisesRegex(ValueError, "scheduler.bin"): check_files(native, True)

    @unittest.skipUnless(importlib.util.find_spec("torchdata"), "stateful loader runtime is not installed")
    def test_shuffled_loader_keeps_mid_epoch_and_boundary_position(self):
        import torch
        from accelerate import Accelerator
        accelerator = Accelerator(cpu=True, dataloader_config=AccelerateCheckpoint.loader_configuration())
        from torchdata.stateful_dataloader import StatefulDataLoader
        from torchdata.stateful_dataloader.sampler import RandomSampler
        def make(seed):
            return accelerator.prepare(StatefulDataLoader(list(range(20)), batch_size=4,
                sampler=RandomSampler(list(range(20)), generator=torch.Generator().manual_seed(seed)),
                generator=torch.Generator().manual_seed(seed), num_workers=0))
        def batches(loader): return [batch.tolist() for batch in loader]
        for completed in [2, 5]:
            with self.subTest(completed=completed):
                loader = make(31)
                iterator = iter(loader)
                for _ in range(completed): next(iterator)
                state = copy.deepcopy(loader.state_dict())
                epoch = int(loader.end_of_dataloader)
                expected = [batch.tolist() for batch in iterator]
                if epoch: expected = batches(loader)
                restored = make(711)
                restored.load_state_dict(state)
                restored.set_epoch(epoch)
                self.assertEqual(batches(restored), expected)
                self.assertEqual(batches(restored), batches(loader))


if __name__ == "__main__": unittest.main()

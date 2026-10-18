"""Check random-window data recovery without loading or training a model."""
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

from chronos_checkpoint import ChronosCheckpoint
from training_checkpoint_tests import native_files
import training_checkpoint_tests as fixtures


class ChronosPositionTests(unittest.TestCase):
    def test_missing_or_wrong_window_position_cannot_declare_complete_state(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve(); value = fixtures.TrainingCheckpointTests().value(root)
            recovery = ChronosCheckpoint(value)
            native = Path(value["output_root"]) / "checkpoints/checkpoint-3"; native_files(native)
            (native / "data-position.json").write_text('{"schema_version":1,"batches":2}')
            (native / "dataloader.pt").write_bytes(b"protocol-fixture")
            with self.assertRaisesRegex(ValueError, "random-window position"): recovery.mark(native)
            (native / "data-position.json").write_text('{"schema_version":1,"batches":3}')
            recovery.mark(native)
            self.assertEqual(json.loads(recovery.catalog.read_text())["step"], 3)
            (native / "dataloader.pt").unlink()
            with self.assertRaisesRegex(ValueError, "random-window position"): recovery.mark(native)


@unittest.skipUnless(importlib.util.find_spec("chronos") and importlib.util.find_spec("torchdata"), "stateful forecast runtime is not installed")
class ChronosLoaderTests(unittest.TestCase):
    def test_resume_selects_the_same_next_windows_with_an_independent_random_state(self):
        import numpy as np
        import torch
        from torchdata.stateful_dataloader import StatefulDataLoader
        from chronos_checkpoint import components
        value = {"parameters": {"seed": 92}}
        dataset_class, _ = components(value, None)
        def loader():
            dataset = dataset_class(inputs=[{"target": np.arange(80 + index, dtype="float32")} for index in range(3)],
                context_length=32, prediction_length=8, batch_size=2, output_patch_size=16, min_past=8, mode="train")
            return StatefulDataLoader(dataset, batch_size=None, num_workers=0, generator=torch.Generator().manual_seed(92))
        original = loader(); iterator = iter(original)
        for _ in range(3): next(iterator)
        saved = original.state_dict()
        expected = [next(iterator) for _ in range(9)]
        np.random.seed(9); np.random.random(97)
        restored = loader(); restored.load_state_dict(saved)
        resumed = iter(restored)
        for row in expected:
            actual = next(resumed)
            self.assertEqual(set(actual), set(row))
            for key in row:
                if isinstance(row[key], torch.Tensor): torch.testing.assert_close(actual[key], row[key], equal_nan=True)
                else: self.assertEqual(actual[key], row[key])
        self.assertEqual(restored.dataset.batches, 12)


if __name__ == "__main__": unittest.main()

"""Check small reader snapshots with synthetic tensors, without model execution."""
from pathlib import Path
import shutil
import tempfile
import unittest
import torch
from safetensors.torch import load_file
from reader_candidates import copy_candidate, save_candidate, saved_candidates


class ReaderCandidateTests(unittest.TestCase):
    def test_snapshots_exclude_encoder_and_preserve_each_saved_reader(self):
        with tempfile.TemporaryDirectory() as temp:
            model = torch.nn.Module()
            model.encoder = torch.nn.Linear(2,2)
            model.reader = torch.nn.Linear(2,2)
            first = save_candidate(model, temp, 0)
            original = load_file(first['path'])['reader.weight'].clone()
            with torch.no_grad(): model.reader.weight.add_(1)
            second = save_candidate(model, temp, 20)
            self.assertEqual([entry['step'] for entry in saved_candidates(temp)], [0,20])
            self.assertFalse(any(key.startswith('encoder.') for key in load_file(second['path'])))
            self.assertTrue(torch.equal(load_file(first['path'])['reader.weight'], original))
            self.assertFalse(first['resumable'])


    def test_retention_rotates_at_capacity_and_keeps_copied_recovery_weights(self):
        for initial in (False, True):
            with self.subTest(initial=initial), tempfile.TemporaryDirectory() as temp:
                root = Path(temp)
                model = torch.nn.Linear(2, 1)
                if initial:
                    save_candidate(model, root, 0)
                for step in range(1, 33):
                    save_candidate(model, root, step)
                    entries = saved_candidates(root)
                    expected = ([0] if initial else []) + list(range(max(1, step - 30 + initial), step + 1))
                    self.assertEqual([entry["step"] for entry in entries], expected)
                    self.assertEqual(len(list((root / "reader-candidates").glob("step-*"))), len(expected))
                    if step == 30:
                        shutil.copytree(root / "reader-candidates", root / "recovery", copy_function=copy_candidate)
                self.assertFalse((root / "reader-candidates/step-1").exists())
                self.assertTrue((root / "recovery/step-1/model.safetensors").is_file())


if __name__ == '__main__': unittest.main()

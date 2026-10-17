"""Check small reader snapshots with synthetic tensors, without model execution."""
from pathlib import Path
import tempfile
import unittest
import torch
from safetensors.torch import load_file
from reader_candidates import save_candidate, saved_candidates


class ReaderCandidateTests(unittest.TestCase):
    def test_snapshots_exclude_encoder_and_preserve_each_saved_reader(self):
        with tempfile.TemporaryDirectory() as temp:
            model = torch.nn.Module()
            model.encoder = torch.nn.Linear(2,2)
            model.reader = torch.nn.Linear(2,2)
            first = save_candidate(model, temp, 10)
            original = load_file(first['path'])['reader.weight'].clone()
            with torch.no_grad(): model.reader.weight.add_(1)
            second = save_candidate(model, temp, 20)
            self.assertEqual([entry['step'] for entry in saved_candidates(temp)], [10,20])
            self.assertFalse(any(key.startswith('encoder.') for key in load_file(second['path'])))
            self.assertTrue(torch.equal(load_file(first['path'])['reader.weight'], original))
            self.assertFalse(first['resumable'])


if __name__ == '__main__': unittest.main()

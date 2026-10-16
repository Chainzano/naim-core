"""Check checkpoint file restoration with synthetic tensors only."""
import json
import tempfile
import unittest
from pathlib import Path

import torch
from safetensors.torch import load_file, save_file

from progress import Progress
from speech_checkpoint import restore


class CheckpointTests(unittest.TestCase):
    def package(self, root, tensor=None):
        base = root / "source/asr"
        base.mkdir(parents=True)
        (base / "asr-config.json").write_text(json.dumps({"ctc_blank_logit_bias": -.5}))
        (base / "words.json").write_text('["one", "two"]')
        save_file({"reader.weight": torch.ones(2, 2)}, base / "reader.safetensors")
        checkpoint = root / "source/checkpoint-12/model.safetensors"
        checkpoint.parent.mkdir()
        save_file({"reader.weight": tensor if tensor is not None else torch.full((2, 2), 2.),
                   "encoder.weight": torch.zeros(3, 3)}, checkpoint)
        return {"job_id": "restore", "base_model_path": str(base), "output_root": str(root / "output"),
                "training_config": {"checkpoint_path": str(checkpoint), "checkpoint_source_job_id": "source",
                                    "checkpoint_step": 12, "gpu_ids": []}}

    def test_restores_trained_reader_preserves_source_and_requires_calibration(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            job = self.package(root)
            original = (Path(job["base_model_path"]) / "reader.safetensors").read_bytes()
            restore(job, Progress(job))
            artifact = root / "output/asr"
            self.assertTrue(torch.equal(load_file(artifact / "reader.safetensors")["reader.weight"], torch.full((2, 2), 2.)))
            self.assertEqual(set(load_file(artifact / "reader.safetensors")), {"reader.weight"})
            self.assertEqual((Path(job["base_model_path"]) / "reader.safetensors").read_bytes(), original)
            self.assertEqual(json.loads((artifact / "asr-config.json").read_text())["ctc_blank_logit_bias"], 0)
            report = json.loads((root / "output/training-report.json").read_text())
            self.assertTrue(report["requires_calibration"])
            self.assertEqual(report["source_checkpoint"]["step"], 12)
            self.assertEqual(report["source_checkpoint"]["job_id"], "source")

    def test_wrong_reader_schema_or_dtype_is_rejected(self):
        for tensor in [torch.ones(3, 2), torch.ones(2, 2, dtype=torch.bfloat16)]:
            with tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                job = self.package(root, tensor)
                with self.assertRaisesRegex(ValueError, "shape or dtype changed"):
                    restore(job, Progress(job))

    def test_file_operation_cannot_allocate_a_gpu(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            job = self.package(root)
            job["training_config"]["gpu_ids"] = ["0"]
            with self.assertRaisesRegex(ValueError, "must not allocate a GPU"):
                restore(job, Progress(job))


if __name__ == "__main__":
    unittest.main()

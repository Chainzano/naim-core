"""Exercise visual SFT records with a real tokenizer and image decoder."""
import json
import importlib.util
import os
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from executors.hf_multimodal import dataset


class VisualDataTests(unittest.TestCase):
    @unittest.skipUnless(importlib.util.find_spec("PIL"), "requires an image framework pack")
    def test_diffusion_inputs_are_decoded_and_prepared_before_gpu_work(self):
        from PIL import Image
        from executor_sdk import artifact
        from executors.diffusion import imagefolder
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); data = root / "data"; data.mkdir()
            Image.new("RGB", (80, 40), "blue").save(data / "source.png")
            (data / "train.jsonl").write_text(json.dumps({"image": {"path": "source.png"}, "caption": ["blue image"]}) + "\n")
            environment = {"NAIM_EXECUTOR_OUTPUT": str(root / "output"), "NAIM_TRAINING_JOB_ID": "image-inputs", "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            value = {"job_id": "image-inputs", "assignment_id": 1, "output_root": str(root / "output"),
                     "parameters": {"resolution": 64}, "inputs": {"dataset": artifact("dataset", data)}}
            with patch.dict(os.environ, environment):
                prepared = imagefolder(value)
            self.assertEqual(prepared["format"], "diffusers-imagefolder-v1")
            self.assertEqual(prepared["splits"], {"train": 1})
            folder = Path(prepared["path"])
            with Image.open(folder / "image-000000000.png") as image:
                self.assertEqual(image.size, (64, 64))
            self.assertEqual(json.loads((folder / "metadata.jsonl").read_text())["text"], "blue image")

    @unittest.skipUnless(importlib.util.find_spec("PIL"), "requires the HF framework image")
    def test_local_images_and_answer_lists_make_prompt_completion_records(self):
        from PIL import Image
        from tokenizers import Tokenizer
        from tokenizers.models import WordLevel
        from tokenizers.pre_tokenizers import Whitespace
        from transformers import PreTrainedTokenizerFast
        tokenizer = Tokenizer(WordLevel({"[UNK]": 0, "what": 1, "number": 2, "seven": 3}, unk_token="[UNK]"))
        tokenizer.pre_tokenizer = Whitespace()
        processor = SimpleNamespace(tokenizer=PreTrainedTokenizerFast(tokenizer_object=tokenizer, unk_token="[UNK]"))
        with tempfile.TemporaryDirectory() as temp, patch("executors.framework_support.stopped", return_value=False):
            root = Path(temp)
            Image.new("RGB", (28, 28), "red").save(root / "image.png")
            row = {"image": {"path": "image.png"}, "question": "what number", "answer": ["seven"]}
            (root / "test.jsonl").write_text(json.dumps(row) + "\n")
            checked = dataset({"path": str(root)}, "test", processor, {"question_tokens": 2, "answer_tokens": 1})
            self.assertEqual(len(checked), 1)
            restored = checked[0]
            self.assertEqual(restored["images"][0].size, (28, 28))
            self.assertEqual(restored["completion"][0]["content"][0]["text"], "seven")
            self.assertEqual(restored["prompt"][0]["content"][0]["type"], "image")
            row["image"]["path"] = "../outside.png"
            (root / "test.jsonl").write_text(json.dumps(row) + "\n")
            with self.assertRaisesRegex(ValueError, "contained"):
                dataset({"path": str(root)}, "test", processor, {"question_tokens": 2, "answer_tokens": 1})


if __name__ == "__main__":
    unittest.main()

"""Convert real audio records and use the native speech integrity reader."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from executor_sdk import artifact, checksum
from executors.speech_data import convert


class SpeechDataExecutorTests(unittest.TestCase):
    def prepare(self, root, overlap=False):
        import numpy as np
        import soundfile as sf
        source = root / "records"
        source.mkdir()
        for index, split in enumerate(["train", "validation", "test"]):
            rate = 24000
            pcm = .1 * np.sin(2 * np.pi * (440 + (0 if overlap else index) * 40) * np.arange(rate // 10) / rate)
            sf.write(source / (split + ".wav"), pcm, rate)
            (source / (split + ".jsonl")).write_text(json.dumps({"audio": {"path": split + ".wav"},
                "text": split + " words", "language": "en"}) + "\n")
        output = root / "output"
        output.mkdir()
        return {"node_name": "store01", "inputs": {"dataset": artifact("dataset", source, format="naim-records-v1")},
                "parameters": {"audio_column": "audio", "text_column": "text", "language_column": "language", "vocabulary_size": 100}}, output

    def test_native_version_archive_and_train_only_vocabulary(self):
        from input_verification import verify_files
        import soundfile as sf
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            request, output = self.prepare(root)
            with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": "data", "NAIM_EXECUTOR_ASSIGNMENT": "1"}):
                result = convert(request, output)
            target = Path(result["path"])
            version = json.loads((target / "dataset-version.json").read_text())
            verify_files(target, version["files"], checksum(target / "dataset-version.json"))
            self.assertEqual(result["dataset_artifact"]["storage_node_name"], "store01")
            self.assertEqual(result["format"], "naim-speech-dataset-v1")
            words = json.loads((target / "words.json").read_text())
            self.assertIn("train", words)
            self.assertNotIn("validation", words)
            self.assertNotIn("test", words)
            row = json.loads((target / "train.jsonl").read_text())
            info = sf.info(target / row["audio_path"])
            self.assertEqual((info.samplerate, info.channels), (16000, 1))
            self.assertTrue(Path(result["dataset_artifact"]["archive_path"]).is_file())
            # Use the existing native consumer, including archive and file
            # hashes, rather than checking only the converter's own metadata.
            from speech_dataset import materialize
            import shutil
            cache = root / "native-cache"
            cache.mkdir()
            shutil.copyfile(result["dataset_artifact"]["archive_path"], cache / "dataset.tar")
            job = {"job_id": "native-input", "assignment_id": 1, "output_root": str(output),
                   "dataset_source": "train.jsonl", "training_config": {
                       "dataset_root": str(cache), "dataset_artifact": result["dataset_artifact"],
                       "validation_source": "validation.jsonl", "word_vocabulary_source": "words.json"}}
            materialize(job)
            self.assertTrue(Path(job["dataset_source"]).is_file())
            self.assertTrue(Path(job["training_config"]["word_vocabulary_source"]).is_file())

    def test_audio_overlap_between_splits_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            request, output = self.prepare(Path(temp), overlap=True)
            with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": "data", "NAIM_EXECUTOR_ASSIGNMENT": "1"}):
                with self.assertRaisesRegex(ValueError, "overlap"):
                    convert(request, output)


if __name__ == "__main__":
    unittest.main()

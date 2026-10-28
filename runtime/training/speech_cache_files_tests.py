"""Keep cache dictionaries portable without duplicating frozen model weights."""
from pathlib import Path
import json
import tempfile
import unittest

from speech_cache import copy_vocabulary, load_feature_partitions


class FeaturePartitionTests(unittest.TestCase):
    def setUp(self):
        import numpy as np
        import soundfile as sf
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        sf.write(self.root / "voice.wav", np.zeros(1600), 16000, subtype="PCM_16")
        self.row = {"audio_path": "voice.wav", "text": "Sample speech", "language": "en"}
        self.training = self.root / "train.jsonl"
        self.validation = self.root / "validation.jsonl"
        self.training.write_text(json.dumps(self.row) + "\n")
        self.validation.write_text("")
        self.job = {"dataset_source": str(self.training), "training_config": {
            "dataset_root": str(self.root), "validation_source": str(self.validation),
            "feature_split": "train_and_validation"}}

    def test_training_only_features_keep_all_training_rows(self):
        from audio_ctc import load_manifest
        rows, validation = load_feature_partitions(self.job)
        self.assertEqual(len(rows), 1)
        self.assertEqual(validation, [])
        self.assertEqual(rows[0]["text"], "sample speech")
        with self.assertRaisesRegex(ValueError, "speech dataset is empty"):
            load_manifest(self.validation)

    def test_validation_only_features_require_validation_rows(self):
        self.job["training_config"]["feature_split"] = "validation"
        with self.assertRaisesRegex(ValueError, "speech dataset is empty"):
            load_feature_partitions(self.job)
        self.training.unlink()
        self.validation.write_text(json.dumps(self.row) + "\n")
        rows, validation = load_feature_partitions(self.job)
        self.assertEqual(rows, [])
        self.assertEqual(len(validation), 1)

    def test_optional_validation_still_rejects_invalid_rows(self):
        self.validation.write_text(json.dumps({**self.row, "text": ""}) + "\n")
        with self.assertRaisesRegex(ValueError, "requires audio_path, text and language"):
            load_feature_partitions(self.job)

    def test_selected_sources_are_complete_for_each_requested_partition(self):
        self.row["dataset_source_name"] = "additional"
        self.training.write_text(json.dumps(self.row) + "\n")
        config = self.job["training_config"]
        config.update(feature_sources=["additional"], dataset_sources=[{
            "name": "additional", "dataset_root": str(self.root)}])
        self.assertEqual(len(load_feature_partitions(self.job)[0]), 1)
        config["feature_sources"] = ["additional", "missing"]
        with self.assertRaisesRegex(ValueError, "feature source selection is incomplete"):
            load_feature_partitions(self.job)
        config["feature_sources"] = ["additional"]
        config["feature_split"] = "validation"
        self.validation.write_text(json.dumps(self.row) + "\n")
        self.assertEqual(len(load_feature_partitions(self.job)[1]), 1)


class CacheVocabularyTests(unittest.TestCase):
    def test_only_decoder_files_are_copied_from_a_saved_reader(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "reader"; source.mkdir()
            (source / "words.json").write_text('["<unk>","word"]')
            (source / "prototypes.safetensors").write_bytes(b"word-vectors")
            (source / "reader.safetensors").write_bytes(b"reader-weights")
            (source / "audio_encoder").mkdir()
            (source / "audio_encoder/model.safetensors").write_bytes(b"encoder-weights")
            target = root / "cache/vocabulary"
            copy_vocabulary(source, target)
            self.assertEqual((target / "words.json").read_bytes(), (source / "words.json").read_bytes())
            self.assertEqual((target / "prototypes.safetensors").read_bytes(), b"word-vectors")
            self.assertEqual({path.name for path in target.iterdir()}, {"words.json", "prototypes.safetensors"})


if __name__ == "__main__":
    unittest.main()

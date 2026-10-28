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


class CacheVerificationTests(unittest.TestCase):
    def test_prepared_workflow_cache_is_not_hashed_again_by_native_workers(self):
        import os
        from types import SimpleNamespace
        from unittest.mock import patch
        import torch
        from safetensors.torch import save_file
        from executor_sdk import artifact, checksum
        from executors.framework_support import FrameworkProgress
        from executors.speech import native_job
        from speech_cache import CachedSpeechDataset
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            data_root = root / "data"; data_root.mkdir()
            row = {"sha256": "recording", "text": "hello", "language": "en"}
            (data_root / "train.jsonl").write_text(json.dumps(row) + "\n")
            data = artifact("dataset", data_root, format="naim-speech-dataset-v1")
            cache = root / "cache"; cache.mkdir()
            (cache / "vocabulary").mkdir()
            (cache / "vocabulary/preprocessor_config.json").write_text('{"sampling_rate":16000}')
            shard = cache / "shard.safetensors"
            save_file({"features": torch.ones(3, 8, dtype=torch.bfloat16)}, str(shard))
            (cache / "index-rank-0.json").write_text(json.dumps([
                {"id": "recording", "shard": shard.name, "offset": 0, "frames": 3}]))
            (cache / "feature-cache.json").write_text(json.dumps({"complete": True,
                "encoder_sha256": "encoder", "base_config_sha256": "config", "audio_feature_layer": "last",
                "files": [{"path": name, "sha256": checksum(cache / name)}
                          for name in [shard.name, "index-rank-0.json"]]}))
            selected = artifact("cache", cache, format="gemma-audio-features-v1", dataset_id=data["sha256"])
            value = {"job_id": "verification", "assignment_id": 1, "operation": "train",
                     "output_root": str(root / "output"), "parameters": {}, "inputs": {"features": selected},
                     "resources": {"gpu_ids": ["0", "3"], "image": "fixture"}}
            with patch.dict(os.environ, {"NAIM_TRAINING_VERIFICATION_ROOT": str(root / "receipts"),
                                         "NAIM_EXECUTOR_OUTPUT": value["output_root"],
                                         "NAIM_TRAINING_JOB_ID": value["job_id"], "NAIM_EXECUTOR_ASSIGNMENT": "1"}):
                original_open = Path.open
                reads = []
                def trace(path, *args, **kwargs):
                    if path == shard: reads.append(path)
                    return original_open(path, *args, **kwargs)
                with patch.object(Path, "open", trace):
                    job = native_job(value, data, {"path": str(root / "model")})
                self.assertEqual(len(reads), 1)
                reads.clear()
                with patch.object(Path, "open", trace):
                    dataset = CachedSpeechDataset(job["training_config"]["feature_cache_paths"], [row],
                        SimpleNamespace(encode=lambda _: [1]), FrameworkProgress(value))
                self.assertEqual(reads, [])
                self.assertEqual(dataset[0]["cached_features"].shape, (3, 8))


if __name__ == "__main__":
    unittest.main()

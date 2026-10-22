"""Exercise corpus archives, source isolation and feature bindings on real files."""
import csv
import io
import json
import os
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from executor_sdk import artifact, checksum
from executors.speech_corpus import prepare
from executors.speech_inputs import bind_features, compose


class InputWorkflowTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.output = self.root / "output"
        self.output.mkdir()
        environment = patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(self.output),
            "NAIM_TRAINING_JOB_ID": "fixture", "NAIM_EXECUTOR_ASSIGNMENT": "1"})
        environment.start()
        self.addCleanup(environment.stop)

    def corpus(self, missing=False):
        import numpy as np
        import soundfile as sf
        root = self.root / "source"
        (root / "README.md").parent.mkdir()
        (root / "README.md").write_text("CC0 fixture")
        for language_index, language in enumerate(["en", "ru"]):
            for split_index, split in enumerate(["dev", "test"]):
                path = root / "transcript" / language / (split + ".tsv")
                path.parent.mkdir(parents=True, exist_ok=True)
                with path.open("w", newline="") as stream:
                    writer = csv.DictWriter(stream, delimiter="\t", fieldnames=["client_id", "sentence", "path"])
                    writer.writeheader()
                    writer.writerow({"client_id": language + "-" + split, "sentence": "hello words" if language == "en" else "привет мир",
                                     "path": language + "-" + split + ".wav"})
                shard = root / "audio" / language / split / "part.tar"
                shard.parent.mkdir(parents=True)
                with tarfile.open(shard, "w") as archive:
                    if missing and language == "ru" and split == "test":
                        continue
                    audio = io.BytesIO()
                    frequency = 200 + 100 * (language_index * 2 + split_index)
                    sf.write(audio, np.sin(np.arange(2400) * 2 * np.pi * frequency / 24000) * .1, 24000, format="WAV")
                    payload = audio.getvalue()
                    entry = tarfile.TarInfo("clips/" + language + "-" + split + ".wav")
                    entry.size = len(payload)
                    archive.addfile(entry, io.BytesIO(payload))
        return {"node_name": "store01", "output_root": str(self.output), "parameters": {"languages": ["en", "ru"]},
                "inputs": {"source": artifact("dataset", root, provenance={"revision": "a" * 40})}}

    def test_official_partitions_keep_audio_and_original_transcripts(self):
        import soundfile as sf
        request = self.corpus()
        output = prepare(request)
        self.assertEqual(output["splits"], {"train": 0, "validation": 2, "test": 2})
        root = Path(output["path"])
        rows = [json.loads(line) for line in (root / "test.jsonl").read_text().splitlines()]
        self.assertEqual({row["language"] for row in rows}, {"en", "ru"})
        self.assertTrue(all(row["original_text"] and row["speaker_id"] for row in rows))
        self.assertEqual(json.loads((root / "words.json").read_text()), ["<unk>"])
        for row in rows:
            info = sf.info(root / row["audio_path"])
            self.assertEqual((info.samplerate, info.channels), (16000, 1))
        self.assertFalse(output["inspection"]["remote_code_executed"])

    def test_missing_official_audio_blocks_preparation(self):
        with self.assertRaisesRegex(ValueError, "missing 1 recordings"):
            prepare(self.corpus(missing=True))

    def test_feature_set_checks_union_coverage_and_encoder_compatibility(self):
        data_root = self.root / "data"
        data_root.mkdir()
        for split, identity in [("train", "train-audio"), ("validation", "dev-audio")]:
            (data_root / (split + ".jsonl")).write_text(json.dumps({"sha256": identity}) + "\n")
        data = artifact("dataset", data_root, format="naim-speech-dataset-v1")
        caches = []
        for index, identity in enumerate(["train-audio", "dev-audio"]):
            root = self.root / str(index)
            root.mkdir()
            (root / "vocabulary").mkdir()
            (root / "vocabulary/preprocessor_config.json").write_text('{"sampling_rate":16000}')
            (root / "feature-cache.json").write_text(json.dumps({"complete": True, "encoder_sha256": "encoder",
                "base_config_sha256": "config", "audio_feature_layer": "layer"}))
            (root / "index-rank-0.json").write_text(json.dumps([{"id": identity}]))
            caches.append(artifact("cache", root, format="gemma-audio-features-v1"))
        value = {"job_id": "binding", "assignment_id": 1, "node_name": "buildhost", "output_root": str(self.output),
                 "inputs": {"dataset": data, "caches": caches}}
        with self.assertRaisesRegex(ValueError, "do not cover"):
            bind_features({**value, "inputs": {"dataset": data, "caches": caches[:1]}})
        result = bind_features(value)
        self.assertEqual(result["dataset_id"], data["sha256"])
        self.assertEqual(set(result["dependency_bindings"]), {"dataset", "cache-0", "cache-1"})
        self.assertEqual(len(list(Path(result["path"]).iterdir())), 1)
        second = self.root / "different"; second.mkdir()
        metadata = Path(caches[1]["path"]) / "feature-cache.json"
        doc = json.loads(metadata.read_text()); doc["encoder_sha256"] = "other"
        metadata.write_text(json.dumps(doc))
        caches[1] = artifact("cache", metadata.parent, format="gemma-audio-features-v1")
        with self.assertRaisesRegex(ValueError, "different encoders"):
            bind_features({**value, "output_root": str(second)})

    def test_exported_encoder_configuration_needs_exact_source_proofs(self):
        from acoustic_identity import encoder_configuration
        import hashlib
        audio = {"model_type": "gemma4_audio", "hidden_size": 1024, "hidden_act": "silu"}
        original = json.dumps({"audio_config": audio, "text_config": {"hidden_size": 512}})
        exported = json.dumps({**audio, "architectures": ["Gemma4AudioModel"], "transformers_version": "export"})
        self.assertEqual(encoder_configuration(original), encoder_configuration(exported))
        data_root = self.root / "proof-data"; data_root.mkdir()
        for split, identity in [("train", "train"), ("validation", "dev")]:
            (data_root / (split + ".jsonl")).write_text(json.dumps({"sha256": identity}) + "\n")
        caches = []
        for index, (identity, document) in enumerate([("train", original), ("dev", exported)]):
            root = self.root / ("proof-cache-" + str(index)); root.mkdir()
            (root / "vocabulary").mkdir()
            (root / "vocabulary/preprocessor_config.json").write_text('{"sampling_rate":16000}')
            (root / "feature-cache.json").write_text(json.dumps({"complete": True,
                "encoder_sha256": "same", "base_config_sha256": hashlib.sha256(document.encode()).hexdigest(),
                "audio_feature_layer": "last_audio_layer"}))
            (root / "index-rank-0.json").write_text(json.dumps([{"id": identity}]))
            caches.append(artifact("cache", root, format="gemma-audio-features-v1"))
        value = {"job_id": "proof-binding", "assignment_id": 1, "output_root": str(self.output),
                 "inputs": {"dataset": artifact("dataset", data_root, format="naim-speech-dataset-v1"), "caches": caches}}
        with self.assertRaisesRegex(ValueError, "different encoders"):
            bind_features(value)
        with self.assertRaisesRegex(ValueError, "different encoders"):
            bind_features({**value, "parameters": {"source_config_documents": [original, json.dumps(audio)]}})
        result = bind_features({**value, "parameters": {"source_config_documents": [original, exported]}})
        metadata = json.loads((Path(result["path"]) / "feature-set.json").read_text())
        self.assertEqual(metadata["compatibility"]["configuration_kind"], "canonical")
        self.assertEqual(metadata["source_config_documents"], [original, exported])
        self.assertNotEqual(encoder_configuration(original), encoder_configuration(json.dumps({**audio, "hidden_act": "relu"})))
        (self.root / "proof-cache-1/vocabulary/preprocessor_config.json").write_text('{"sampling_rate":8000}')
        caches[1] = artifact("cache", self.root / "proof-cache-1", format="gemma-audio-features-v1")
        with self.assertRaisesRegex(ValueError, "different encoders"):
            bind_features({**value, "parameters": {"source_config_documents": [original, exported]}})

    def test_composition_removes_training_leakage_and_keeps_vocabulary(self):
        def dataset(name, rows):
            root = self.root / name; root.mkdir()
            for split, values in rows.items():
                (root / (split + ".jsonl")).write_text("".join(json.dumps(row) + "\n" for row in values))
            (root / "words.json").write_text('["<unk>", "train"]')
            (root / "dataset-version.json").write_text(json.dumps({"version": name}))
            return artifact("dataset", root, format="naim-speech-dataset-v1", splits={key: len(items) for key, items in rows.items()})
        def row(identity, text):
            return {"pcm_sha256": identity, "sha256": identity, "source": "fixture", "source_id": identity,
                    "text": text, "language": "en"}
        original = dataset("train", {"train": [row("kept", "train"), row("closed", "test")],
                                      "validation": [row("dev", "dev")], "test": [row("old", "old test")]})
        checks = dataset("checks", {"validation": [row("new-dev", "new dev")], "test": [row("closed", "test")]})
        original_metadata = json.dumps(checks, sort_keys=True)
        result = compose({"job_id": "compose", "assignment_id": 1, "node_name": "store01",
                          "output_root": str(self.output), "inputs": {"training": original, "checks": checks}})
        root = Path(result["path"])
        self.assertEqual(result["splits"], {"validation": 2, "test": 1, "regression-test": 1, "train": 1})
        self.assertEqual((root / "words.json").read_bytes(), (Path(original["path"]) / "words.json").read_bytes())
        self.assertEqual(json.loads((root / "quality.json").read_text())["training_exclusions"], {"pcm_sha256": 1})
        self.assertEqual(json.dumps(checks, sort_keys=True), original_metadata)


if __name__ == "__main__":
    unittest.main()

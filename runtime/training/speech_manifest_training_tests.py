"""Check manifest paths, protected speech and bounded native publication."""
import hashlib
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np
import soundfile as sf

from executor_sdk import artifact
from executors.speech_manifest_training import prepare


class ManifestTrainingTests(unittest.TestCase):
    def setUp(self):
        self.environment = tempfile.TemporaryDirectory()
        self.addCleanup(self.environment.cleanup)
        environment = patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": self.environment.name,
            "NAIM_TRAINING_JOB_ID": "manifest", "NAIM_EXECUTOR_ASSIGNMENT": "1"})
        environment.start()
        self.addCleanup(environment.stop)

    def example(self, root):
        source, checks, card, output = [root / name for name in ["source", "checks", "card", "output"]]
        for path in [source, checks, card, output]: path.mkdir()
        corpus = source / "train" / "crowd"
        (corpus / "files").mkdir(parents=True)
        rows = []
        for index, text in enumerate(["защищённая фраза", "новая запись", "ещё одна запись"]):
            audio = corpus / "files" / (str(index) + ".wav")
            samples = (np.sin(np.arange(3200) * (index + 1) * .2) * 2000).astype("int16")
            sf.write(audio, samples, 16000, subtype="PCM_16")
            rows.append({"audio_filepath": "files/" + audio.name, "text": text})
        (corpus / "manifest.jsonl").write_text("".join(json.dumps(row, ensure_ascii=False) + "\n" for row in rows))
        (checks / "test.jsonl").write_text(json.dumps({"source": "prior", "source_id": "one", "text": "защищённая фраза", "pcm_sha256": "a" * 64}) + "\n")
        (card / "README.md").write_text("Original corpus description and license")
        return {"job_id": "manifest", "assignment_id": 1, "node_name": "store01", "output_root": str(output),
            "inputs": {"source": artifact("dataset", source), "checks": [artifact("dataset", checks, splits={"test": 1})],
                       "source_card": artifact("dataset", card)},
            "parameters": {"manifest_files": ["train/crowd/manifest.jsonl"], "audio_column": "audio_filepath", "text_column": "text",
                "speaker_column": "", "audio_suffix": "", "source_name": "new-crowd", "language": "ru", "version": "checked",
                "max_train_hours": 1, "max_audio_seconds": 30, "sample_seed": 44}}

    def test_only_new_training_audio_is_published_and_unknown_speakers_stay_unknown(self):
        with tempfile.TemporaryDirectory() as temp:
            value = self.example(Path(temp))
            with patch("executors.speech_manifest_training.stopped", return_value=False), \
                    patch("executors.speech_manifest_training.emit"), patch("executors.speech_inputs.stopped", return_value=False):
                result = prepare(value)
            self.assertEqual(result["splits"], {"train": 2, "validation": 0, "test": 0})
            self.assertEqual(result["inspection"]["exclusions"]["text"], 1)
            self.assertEqual(result["inspection"]["training"]["ru"]["unknown_speaker_rows"], 2)
            root = Path(result["path"])
            rows = [json.loads(line) for line in (root / "train.jsonl").read_text().splitlines()]
            self.assertTrue(all(row["text"] != "защищённая фраза" for row in rows))
            for row in rows:
                pcm, rate = sf.read(root / row["audio_path"], dtype="int16")
                self.assertEqual(rate, 16000)
                self.assertEqual(hashlib.sha256(pcm.tobytes()).hexdigest(), row["pcm_sha256"])
            self.assertTrue((root / "licenses/source-README.md").is_file())

    def test_manifest_cannot_escape_the_checked_root(self):
        with tempfile.TemporaryDirectory() as temp:
            value = self.example(Path(temp))
            value["parameters"]["manifest_files"] = ["../outside.jsonl"]
            with patch("executors.speech_inputs.stopped", return_value=False), self.assertRaises(ValueError):
                prepare(value)

    def test_separate_metadata_selects_one_audio_prefix_and_records_its_identity(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            value = self.example(root)
            audio = Path(value["inputs"]["source"]["path"]) / "train/crowd"
            source_manifest = audio / "manifest.jsonl"
            rows = [json.loads(line) for line in source_manifest.read_text().splitlines()]
            for row in rows:
                row["audio_filepath"] = "crowd/" + row["audio_filepath"]
            rows.append({"audio_filepath": "farfield/missing.wav", "text": "другой раздел"})
            metadata = root / "metadata"; metadata.mkdir()
            (metadata / "manifest.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            source_manifest.unlink()
            value["inputs"].update(source=artifact("dataset", audio), manifests=artifact("dataset", metadata))
            value["parameters"].update(manifest_files=["manifest.jsonl"], audio_path_prefix="crowd")
            with patch("executors.speech_manifest_training.stopped", return_value=False), \
                    patch("executors.speech_manifest_training.emit"), patch("executors.speech_inputs.stopped", return_value=False):
                result = prepare(value)
            self.assertEqual(result["splits"]["train"], 2)
            self.assertEqual(result["inspection"]["exclusions"]["outside_audio_prefix"], 1)
            self.assertEqual(result["inspection"]["metadata_artifact_id"], value["inputs"]["manifests"]["sha256"])
            sources = json.loads((Path(result["path"]) / "sources.json").read_text())
            self.assertEqual(sources["source_files"][0]["artifact_id"], value["inputs"]["manifests"]["sha256"])

    def test_an_earlier_independent_check_also_protects_training_preparation(self):
        with tempfile.TemporaryDirectory() as temp:
            value = self.example(Path(temp))
            earlier = Path(temp) / "earlier"; earlier.mkdir()
            (earlier / "test.jsonl").write_text(json.dumps({"source": "prior-independent", "source_id": "one", "text": "новая запись"}) + "\n")
            value["inputs"]["checks"].append(artifact("dataset", earlier, splits={"test": 1}))
            with patch("executors.speech_manifest_training.stopped", return_value=False), \
                    patch("executors.speech_manifest_training.emit"), patch("executors.speech_inputs.stopped", return_value=False):
                output = prepare(value)
            self.assertEqual(output["splits"]["train"], 1)
            self.assertEqual(output["inspection"]["exclusions"]["text"], 2)
            ids = [item["sha256"] for item in value["inputs"]["checks"]]
            self.assertEqual(output["inspection"]["protected_checks"], ids)
            self.assertEqual(json.loads((Path(output["path"]) / "sources.json").read_text())["protected_checks"], ids)

    def test_training_speakers_can_add_recordings_but_held_out_speakers_cannot(self):
        with tempfile.TemporaryDirectory() as temp:
            value = self.example(Path(temp))
            root = Path(value["inputs"]["source"]["path"])
            manifest = root / "train/crowd/manifest.jsonl"
            rows = [json.loads(line) for line in manifest.read_text().splitlines()]
            for row, speaker in zip(rows, ["other", "known-training", "held-out"]):
                row["speaker"] = speaker
            manifest.write_text("".join(json.dumps(row) + "\n" for row in rows))
            value["inputs"]["source"] = artifact("dataset", root)
            prior = Path(value["inputs"]["checks"][0]["path"])
            (prior / "train.jsonl").write_text(json.dumps({"source": "prior", "source_id": "old-training", "text": "старый текст", "speaker_id": "known-training"}) + "\n")
            with (prior / "test.jsonl").open("a") as stream:
                stream.write(json.dumps({"source": "prior", "source_id": "held", "text": "контрольный текст", "speaker_id": "held-out"}) + "\n")
            value["inputs"]["checks"] = [artifact("dataset", prior, splits={"train": 1, "test": 2})]
            value["parameters"]["speaker_column"] = "speaker"
            with patch("executors.speech_manifest_training.stopped", return_value=False), \
                    patch("executors.speech_manifest_training.emit"), patch("executors.speech_inputs.stopped", return_value=False):
                output = prepare(value)
            retained = [json.loads(line) for line in (Path(output["path"]) / "train.jsonl").read_text().splitlines()]
            self.assertEqual(len(retained), 1)
            self.assertEqual(retained[0]["speaker_id"], "known-training")
            self.assertEqual(output["inspection"]["exclusions"]["speaker_id"], 1)
            self.assertEqual(output["inspection"]["exclusions"]["text"], 1)


if __name__ == "__main__":
    unittest.main()

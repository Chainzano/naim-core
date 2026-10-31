"""Check portable source publication with the existing native source checker."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from executor_sdk import artifact, checksum
from executors.speech_source import prepare, mix, main
from progress import atomic_json


class SpeechSourceExecutorTests(unittest.TestCase):
    def value(self, root):
        return {"output_root": str(root), "node_name": "store01", "job_id": "source", "assignment_id": 1,
                "parameters": {"repository": "fixture/speech", "revision": "a" * 40,
                    "name": "speech", "version": "fresh-source", "language": "ru", "vocabulary_size": 100,
                    "columns": {"audio": "audio", "text": "text"},
                    "partitions": [{"prefix": split + "/", "split": split, "subset": split} for split in ["train", "validation", "test"]]}}

    def test_worker_identity_comes_from_the_executor_environment(self):
        # The real executor request has no top-level node_name. The supervisor
        # sends the trusted worker identity through its environment.
        value = {"operation": "prepare_source", "parameters": {}}
        with patch.dict(os.environ, {"NAIM_EXECUTOR_NODE": "store01"}), \
                patch("executors.speech_source.request", return_value=value), \
                patch("executors.speech_source.prepare", return_value={"kind": "dataset"}) as prepare_source, \
                patch("executors.speech_source.result") as publish:
            main()
        self.assertEqual(prepare_source.call_args.args[0]["node_name"], "store01")
        publish.assert_called_once_with({"dataset": {"kind": "dataset"}})

    def test_native_checks_run_without_transfer_archive(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            value = self.value(root)
            called = []
            def source(job, progress, *, publish_package):
                called.append((job, publish_package))
                target = Path(job["output_root"])
                files = []
                for split, text in [("train", "привет мир"), ("validation", "проверка"), ("test", "контроль")]:
                    path = target / (split + ".jsonl")
                    path.write_text(json.dumps({"text": text}, ensure_ascii=False) + "\n")
                    files.append({"path": path.name, "size_bytes": path.stat().st_size, "sha256": checksum(path)})
                atomic_json(target / "dataset-version.json", {"format": "naim-speech-dataset-v1", "files": files,
                    "quality": {"valid": True, "splits": {split: {"rows": 1} for split in ["train", "validation", "test"]}}})
            env = {"NAIM_EXECUTOR_OUTPUT": str(root), "NAIM_TRAINING_JOB_ID": "source", "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            with patch.dict(os.environ, env), patch("speech_hub.prepare_hub", side_effect=source):
                result = prepare(value)
            self.assertEqual(len(called), 1)
            self.assertFalse(called[0][1])
            self.assertEqual(called[0][0]["training_config"]["dataset_recipe"]["repo_id"], "fixture/speech")
            self.assertEqual(result["format"], "naim-speech-dataset-v1")
            self.assertEqual(result["dependencies"], [])
            self.assertEqual(result["splits"], {"train": 1, "validation": 1, "test": 1})
            words = json.loads((Path(result["path"]) / "words.json").read_text())
            self.assertEqual(words, ["<unk>", "привет", "мир"])
            manifest = json.loads((Path(result["path"]) / "dataset-version.json").read_text())
            self.assertEqual(manifest["files"][-1]["sha256"], checksum(Path(result["path"]) / "words.json"))
            self.assertFalse(list(root.rglob("*.tar")))

    def test_mixture_keeps_word_ids_and_audio_in_source_versions(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            sources = []
            for name, language, word in [("english", "en", "hello"), ("russian", "ru", "привет")]:
                target = root / name
                target.mkdir()
                for split in ["train", "validation", "test"]:
                    audio = target / (split + ".wav")
                    audio.write_bytes((name + split).encode())
                    row = {"audio_path": audio.name, "sha256": checksum(audio),
                           "source": name, "source_id": split, "text": word + " " + split,
                           "language": language, "duration_seconds": 1,
                           "speaker_id": name + split, "pcm_sha256": name + split}
                    (target / (split + ".jsonl")).write_text(json.dumps(row) + "\n")
                atomic_json(target / "words.json", ["<unk>", word])
                files = [{"path": p.name, "size_bytes": p.stat().st_size, "sha256": checksum(p)} for p in target.iterdir()]
                atomic_json(target / "dataset-version.json", {"format": "naim-speech-dataset-v1", "version": name, "files": files, "quality": {"valid": True}})
                sources.append(artifact("dataset", target, format="naim-speech-dataset-v1", source_name=name,
                    splits={split: 1 for split in ["train", "validation", "test"]}, native_manifest_sha256=checksum(target / "dataset-version.json")))
            model_root = root / "model"
            model_root.mkdir()
            atomic_json(model_root / "words.json", ["<unk>", "original", "hello"])
            output = root / "output"
            output.mkdir()
            value = {"output_root": str(output), "node_name": "store01", "job_id": "mixture", "assignment_id": 1,
                     "inputs": {"sources": sources, "vocabulary_model": artifact("model", model_root)},
                     "parameters": {"version": "new-mixture", "sampling_weights": {"english": .5, "russian": .5},
                                    "vocabulary_languages": [], "vocabulary_max_additions": 100}}
            env = {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": "mixture", "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            with patch.dict(os.environ, env):
                result = mix(value)
            target = Path(result["path"])
            words = json.loads((target / "words.json").read_text())
            self.assertEqual(words[:3], ["<unk>", "original", "hello"])
            self.assertIn("привет", words)
            self.assertNotIn("validation", words)
            self.assertNotIn("test", words)
            self.assertFalse((target / "audio").exists())
            self.assertFalse(list(output.rglob("*.tar")))
            self.assertEqual({d["key"] for d in result["dependencies"]}, {"english", "russian"})
            saved = json.loads((target / "sources.json").read_text())
            self.assertEqual({s["dependency_key"] for s in saved["sources"]}, {"english", "russian"})

    def test_source_split_errors_stop_before_preparation(self):
        with tempfile.TemporaryDirectory() as temp:
            value = self.value(Path(temp))
            value["parameters"]["partitions"] = value["parameters"]["partitions"][:2]
            with self.assertRaisesRegex(ValueError, "official"):
                prepare(value)
            value = self.value(Path(temp))
            value["parameters"]["partitions"][1]["prefix"] = "train/same"
            with self.assertRaisesRegex(ValueError, "overlap"):
                prepare(value)
            self.assertFalse((Path(temp) / "speech").exists())

    def test_confirmation_source_uses_only_test_and_keeps_its_words_out_of_vocabulary(self):
        import io
        from types import SimpleNamespace
        from unittest.mock import Mock
        import numpy as np
        import pyarrow as pa
        import pyarrow.parquet as pq
        import soundfile as sf
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source, output = root / "source", root / "output"
            source.mkdir()
            output.mkdir()
            (source / "README.md").write_text("CC BY fixture")
            audio = io.BytesIO()
            sf.write(audio, np.full(3200, .125, dtype=np.float32), 32000, format="WAV", subtype="FLOAT")
            pq.write_table(pa.Table.from_pylist([{"audio": {"bytes": audio.getvalue(), "path": "clip.wav"},
                                                "text": text} for text in ["unseen confirmation words", "IGNORE_TIME_SEGMENT_IN_SCORING", "words <OVERLAP> words"]]), source / "test.parquet")
            value = self.value(output)
            value["parameters"].update(purpose="confirmation", license="fixture",
                exclude_text_values=["ignore_time_segment_in_scoring"], exclude_text_fragments=["<"],
                partitions=[{"prefix": "test", "split": "test", "subset": "independent-test"}])
            api = Mock()
            api.dataset_info.return_value = SimpleNamespace(sha="a" * 40, siblings=[SimpleNamespace(rfilename="test.parquet")])
            fs = Mock()
            fs.open.side_effect = lambda path, *args, **kwargs: (source / Path(path).name).open("rb")
            env = {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": "source", "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            with patch.dict(os.environ, env), patch("speech_hub.HfApi", return_value=api), \
                    patch("speech_hub.HfFileSystem", return_value=fs), \
                    patch("speech_hub.hf_hub_download", side_effect=lambda repo, filename, **kwargs: str(source / filename)):
                result = prepare(value)
            prepared = Path(result["path"])
            self.assertEqual(result["splits"], {"test": 1})
            self.assertFalse((prepared / "train.jsonl").exists())
            self.assertEqual(json.loads((prepared / "words.json").read_text()), ["<unk>"])
            self.assertEqual(json.loads((prepared / "quality.json").read_text())["purpose"], "confirmation")
            quality = json.loads((prepared / "quality.json").read_text())
            self.assertEqual(quality["training_exclusions"], {"source_text_filter": 2})
            self.assertEqual(quality["resampled_recordings"], 1)
            self.assertEqual(quality["text_filters"]["exclude_text_fragments"], ["<"])
            self.assertFalse(quality["official_evaluation_sets_preserved"])
            row = json.loads((prepared / "test.jsonl").read_text())
            self.assertIsNone(row["speaker_id"])
            self.assertEqual(row["source_sample_rate"], 32000)
            self.assertEqual(row["sample_rate"], 16000)
            self.assertEqual(row["text"], "unseen confirmation words")
            actual, rate = sf.read(prepared / row["audio_path"], dtype="float32")
            self.assertEqual(rate, 16000)
            self.assertEqual(len(actual), 1600)

    def test_source_filters_are_literal_optional_and_reject_empty_patterns(self):
        from speech_text import source_filter
        self.assertFalse(source_filter({})("IGNORE_TIME_SEGMENT_IN_SCORING"))
        excluded = source_filter({"exclude_text_values": [" IGNORE "], "exclude_text_fragments": ["<"]})
        self.assertTrue(excluded("ignore"))
        self.assertTrue(excluded("words <LAUGH>"))
        self.assertFalse(excluded("regular words"))
        for items in [[""], [" "], ["x" * 513], ["x"] * 65, "<"]:
            with self.subTest(items=items), self.assertRaises(ValueError):
                source_filter({"exclude_text_fragments": items})

    def test_confirmation_rejects_training_or_development_partitions(self):
        with tempfile.TemporaryDirectory() as temp:
            value = self.value(Path(temp))
            value["parameters"]["purpose"] = "confirmation"
            with self.assertRaisesRegex(ValueError, "test partitions only"), \
                    patch("speech_hub.prepare_hub") as run:
                prepare(value)
            run.assert_not_called()
            self.assertFalse((Path(temp) / "speech").exists())


if __name__ == "__main__":
    unittest.main()

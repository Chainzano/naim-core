"""Check training-only word extension, identity binding and metadata scope."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

from executor_sdk import artifact
from speech_word_dictionary import bind, extend, prepare


class WordDictionaryTests(unittest.TestCase):
    def setUp(self):
        control = tempfile.TemporaryDirectory()
        self.addCleanup(control.cleanup)
        environment = patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": control.name,
            "NAIM_EXECUTOR_ASSIGNMENT": "1", "NAIM_TRAINING_JOB_ID": "words"})
        environment.start()
        self.addCleanup(environment.stop)

    def fixtures(self, root):
        data, model, output = [root / name for name in ["data", "model", "output"]]
        for path in [data, model, output]: path.mkdir()
        rows = [{"text": "Чай, новый!", "language": "ru"}, {"text": "новый кофе", "language": "ru"}]
        (data / "train.jsonl").write_text("\n".join(json.dumps(row) for row in rows) + "\n")
        for name in ["validation", "test"]:
            (data / (name + ".jsonl")).write_text(json.dumps({"text": "секретный контроль", "language": "ru"}) + "\n")
        (data / "audio.wav").write_bytes(b"unused audio")
        (model / "reader.safetensors").write_bytes(b"unused tensors")
        (model / "asr-config.json").write_text(json.dumps({"decoder": "word_embeddings"}))
        (model / "words.json").write_text(json.dumps(["<unk>", "чай"]))
        return {"job_id": "words", "assignment_id": 1, "output_root": str(output), "parameters": {},
                "inputs": {"dataset": artifact("dataset", data, format="naim-speech-mixture-v1"),
                           "model": artifact("model", model, format="gemma-audio-reader-v1")}}

    def test_stable_ids_training_only_and_exact_binding(self):
        with tempfile.TemporaryDirectory() as directory:
            value = self.fixtures(Path(directory))
            original = Path.open
            def checked_open(path, *args, **kwargs):
                if path.name in {"audio.wav", "reader.safetensors", "validation.jsonl", "test.jsonl"}:
                    raise AssertionError("unused speech payload was read")
                return original(path, *args, **kwargs)
            with patch.object(Path, "open", checked_open):
                dictionary, report = prepare(value)
                value["inputs"]["word_dictionary"] = dictionary
                job = {"training_config": {"vocabulary_policy": "extend", "decoder": "word_embeddings"}}
                bind(value, job)
            words = json.loads((Path(dictionary["path"]) / "words.json").read_text())
            self.assertEqual(words, ["<unk>", "чай", "новый", "кофе"])
            self.assertEqual(report["evaluation"]["oov_words_before"], 3)
            self.assertEqual(report["evaluation"]["oov_words_after"], 0)
            self.assertEqual(job["training_config"]["word_dictionary_sha256"], dictionary["sha256"])
            self.assertFalse(report["acceptance_eligible"])

    def test_bound_limit_reports_remaining_targets_and_is_order_stable(self):
        rows = [{"text": "bbb aaa ccc aaa", "language": "en"}]
        words, counts = extend(["<unk>"], rows, 2)
        self.assertEqual(words, ["<unk>", "aaa", "bbb"])
        self.assertEqual(counts["oov_words_after"], 1)
        self.assertEqual(extend(["<unk>"], list(reversed(rows)), 2), (words, counts))

    def test_invalid_dictionary_and_limit_and_empty_training_fail(self):
        rows = [{"text": "чай", "language": "ru"}]
        for previous in [[], ["чай"], ["<unk>", "чай", "чай"], ["<unk>", 3]]:
            with self.assertRaises(ValueError): extend(previous, rows, 1)
        for maximum in [0, True, 1.5, 1000001]:
            with self.assertRaises(ValueError): extend(["<unk>"], rows, maximum)
        with self.assertRaises(ValueError): extend(["<unk>"], [], 1)
        progress = Mock(); progress.should_stop.return_value = True
        with self.assertRaises(InterruptedError): extend(["<unk>"], rows, 1, progress)

    def test_consumer_rejects_wrong_data_reader_normalizer_or_partition(self):
        for key, changed in [("dataset_id", "f" * 64), ("reader_id", "f" * 64),
                             ("normalizer_sha256", "f" * 64), ("split", "validation"), ("complete", False)]:
            with self.subTest(key=key), tempfile.TemporaryDirectory() as directory:
                value = self.fixtures(Path(directory)); dictionary, _ = prepare(value)
                root = Path(dictionary["path"]); path = root / "word-dictionary.json"
                metadata = json.loads(path.read_text()); metadata[key] = changed; path.write_text(json.dumps(metadata))
                value["inputs"]["word_dictionary"] = artifact("dataset", root, format=dictionary["format"])
                with self.assertRaisesRegex(ValueError, "exact reader"):
                    bind(value, {"training_config": {"vocabulary_policy": "extend", "decoder": "word_embeddings"}})

    def test_consumer_rejects_reordered_ids_or_added_held_out_word(self):
        for words in [["<unk>", "новый", "чай", "кофе"], ["<unk>", "чай", "новый", "кофе", "секретный"]]:
            with self.subTest(words=words), tempfile.TemporaryDirectory() as directory:
                value = self.fixtures(Path(directory)); dictionary, _ = prepare(value)
                root = Path(dictionary["path"]); (root / "words.json").write_text(json.dumps(words))
                value["inputs"]["word_dictionary"] = artifact("dataset", root, format=dictionary["format"])
                with self.assertRaisesRegex(ValueError, "training partition"):
                    bind(value, {"training_config": {"vocabulary_policy": "extend", "decoder": "word_embeddings"}})

    def test_incompatible_training_policy_and_changed_payload_fail(self):
        with tempfile.TemporaryDirectory() as directory:
            value = self.fixtures(Path(directory)); dictionary, _ = prepare(value)
            value["inputs"]["word_dictionary"] = dictionary
            for config in [{"vocabulary_policy": "preserve", "decoder": "word_embeddings"},
                           {"vocabulary_policy": "extend", "decoder": "subword"}]:
                with self.assertRaisesRegex(ValueError, "dictionary extension"): bind(value, {"training_config": config})
            path = Path(dictionary["path"]) / "words.json"; path.write_text('["<unk>"]')
            with self.assertRaises(ValueError):
                bind(value, {"training_config": {"vocabulary_policy": "extend", "decoder": "word_embeddings"}})


if __name__ == "__main__":
    unittest.main()

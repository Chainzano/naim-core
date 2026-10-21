"""Check immutable punctuation transfer, split isolation and real head updates."""
import hashlib
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import numpy as np
import torch
from safetensors.torch import load_file, save_file

from progress import atomic_json
from punctuation_workflow import partition_rows, prepare_data, scores, transfer_head, load_head, train
from speech_punctuation import PunctuationHead


class Progress:
    rank = 0
    stop_reason = ""
    def should_stop(self): return False
    def emit(self, *args, **kwargs): pass
    def verification_progress(self, *args): pass


class PunctuationWorkflowTests(unittest.TestCase):
    def test_groups_and_normalized_held_out_text_do_not_reach_training(self):
        row = lambda text, group: {"text_original": text, "group_id": group}
        selected, excluded = partition_rows({
            "test": [row("Final test?", "test")],
            "validation": [row("FINAL TEST.", "another"), row("Other words.", "test"), row("Development only.", "dev")],
            "train": [row("Final test!", "tr1"), row("Different words.", "dev"), row("Training only.", "tr2"), row("TRAINING ONLY!", "tr3")]})
        self.assertEqual(len(selected["test"]), 1)
        self.assertEqual(len(selected["validation"]), 1)
        self.assertEqual(len(selected["train"]), 1)
        self.assertEqual(excluded, {"validation_held_out_overlap": 2, "train_held_out_overlap": 2, "train_duplicate_text": 1})

    def make_head(self, root):
        root.mkdir()
        atomic_json(root / "words.json", ["<unk>", "hello", "world", "чай"])
        vectors = torch.randn(4, 8).to(torch.bfloat16)
        save_file({"prototypes": vectors}, root / "prototypes.safetensors")
        config = {"hidden_size": 16, "window_words": 96, "vocabulary_sha256": hashlib.sha256((root / "words.json").read_bytes()).hexdigest()}
        atomic_json(root / "config.json", config)
        model = PunctuationHead(vectors, config)
        save_file({k: v for k, v in model.state_dict().items() if k != "prototypes"}, root / "head.safetensors")
        return vectors

    def test_transfer_checks_all_vectors_and_loads_the_unmodified_head(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); head = root / "head"; before = self.make_head(head)
            reference = root / "reference"; reference.mkdir()
            import shutil
            shutil.copyfile(head / "words.json", reference / "words.json")
            shutil.copyfile(head / "prototypes.safetensors", reference / "prototypes.safetensors")
            shutil.copytree(head, reference / "punctuation")
            reader = root / "reader"; reader.mkdir()
            atomic_json(reader / "words.json", ["<unk>", "hello", "world", "чай", "вопрос"])
            extended = torch.cat([before, torch.randn(1, 8).to(torch.bfloat16)])
            save_file({"prototypes": extended}, reader / "prototypes.safetensors")
            proof = transfer_head(reader, reference, root / "target", Progress())
            self.assertTrue(proof["source_ids_and_vectors_unchanged"])
            self.assertEqual((head / "head.safetensors").read_bytes(), (root / "target/head.safetensors").read_bytes())
            old, new = load_head(head, "cpu"), load_head(root / "target", "cpu")
            self.assertEqual(old.predict(["hello", "world"] * 60), new.predict(["hello", "world"] * 60))
            self.assertEqual(old("hello world"), new("hello world"))
            extended[0, 0] += 1
            save_file({"prototypes": extended}, reader / "prototypes.safetensors")
            with self.assertRaisesRegex(ValueError, "unchanged source"):
                transfer_head(reader, reference, root / "bad", Progress())

    def test_source_preparation_uses_raw_columns_and_retains_declared_splits(self):
        import pyarrow as pa
        import pyarrow.parquet as pq
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); (root / "README.md").write_text("Source card")
            for split in ["train", "validation", "test"]:
                items = [{"raw": f"Hello {split} world?", "normalized": "wrong", "lang": "en", "tree": split + "en"},
                         {"raw": f"Привет {split} мир?", "normalized": "wrong", "lang": "ru", "tree": split + "ru"}]
                pq.write_table(pa.Table.from_pylist(items), root / (split + ".parquet"))
            revision = "a" * 40
            info = SimpleNamespace(sha=revision, siblings=[SimpleNamespace(rfilename=split + ".parquet") for split in ["train", "validation", "test"]])
            fs = SimpleNamespace(open=lambda path, *args, **kwargs: (root / Path(path).name).open("rb"))
            values = {"languages": ["en", "ru"], "sources": [{"name": "fixture", "repo_id": "example/text", "revision": revision,
                "text_column": "raw", "language_column": "lang", "group_column": "tree",
                "partitions": [{"prefix": split, "split": split} for split in ["train", "validation", "test"]]}]}
            with (patch("huggingface_hub.HfApi", return_value=SimpleNamespace(dataset_info=lambda *a, **kw: info)),
                  patch("huggingface_hub.HfFileSystem", return_value=fs),
                  patch("huggingface_hub.hf_hub_download", return_value=str(root / "README.md"))):
                quality = prepare_data(values, root / "prepared", Progress())
            self.assertEqual(quality["splits"]["test"]["rows"], 2)
            self.assertEqual(quality["splits"]["train"]["question_rows"], {"en": 1, "ru": 1})
            self.assertIn("Hello test world?", (root / "prepared/test.jsonl").read_text())
            self.assertNotIn("wrong", (root / "prepared/train.jsonl").read_text())

    def test_training_updates_the_head_and_preserves_vectors_and_source(self):
        from transformers import TrainingArguments
        torch.set_num_threads(1)
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; vectors = self.make_head(source)
            original = (source / "head.safetensors").read_bytes()
            data = root / "data"; data.mkdir()
            for split in ["train", "validation"]:
                rows = [{"text_original": "Hello world?", "language": "en"}, {"text_original": "Чай world.", "language": "ru"}]
                (data / (split + ".jsonl")).write_text("\n".join(json.dumps(row) for row in rows))
            def arguments(**kwargs):
                return TrainingArguments(**{**kwargs, "bf16": False, "use_cpu": True, "dataloader_pin_memory": False})
            with patch("punctuation_workflow.load_head", side_effect=lambda path, device: load_head(path, "cpu")), patch("transformers.TrainingArguments", side_effect=arguments):
                measured = train(source, data, root / "trained", {"max_steps": 2, "eval_steps": 1, "batch_size": 2}, Progress())
            self.assertEqual(measured["step"], 2)
            self.assertEqual(measured["selection_split"], "validation")
            self.assertEqual(original, (source / "head.safetensors").read_bytes())
            self.assertNotEqual(original, (root / "trained/head.safetensors").read_bytes())
            self.assertTrue(torch.equal(vectors, load_file(root / "trained/prototypes.safetensors")["prototypes"]))

    def test_fixed_class_metrics_count_false_questions_and_absent_classes(self):
        p, c = np.zeros((4, 4), dtype=int), np.eye(3, dtype=int)
        p[0, 3] = 2; p[1, 1] = 3; p[2, 2] = 1
        measured = scores(p, c)
        self.assertEqual(measured["punctuation"]["question"]["predicted"], 2)
        self.assertEqual(measured["punctuation"]["question"]["f1"], 0)
        self.assertAlmostEqual(measured["punctuation_macro_f1"], 2 / 3)
        self.assertEqual(measured["case_macro_f1"], 1)

    def test_evaluation_reports_sources_and_word_content_without_audio_loading(self):
        from punctuation_workflow import evaluate
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); self.make_head(root / "model")
            data = root / "data"; data.mkdir()
            (data / "test.jsonl").write_text(json.dumps({"text_original": "Hello world?", "language": "en", "source": "fleurs"}))
            measured = evaluate(root / "model", data, "test", "cpu", Progress())
            self.assertTrue(measured["complete"])
            self.assertTrue(measured["word_content_preserved"])
            self.assertEqual(measured["sources"]["fleurs:en"]["words"], 2)
            self.assertEqual(measured["languages"]["en"]["unknown_words"], 0)

    def test_attachment_preserves_reader_weights_and_rejects_another_vocabulary(self):
        from punctuation_workflow import attach_head
        import shutil
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); component = root / "component"; self.make_head(component)
            reader = root / "reader"; reader.mkdir()
            for name in ["words.json", "prototypes.safetensors"]:
                shutil.copyfile(component / name, reader / name)
            (reader / "reader.safetensors").write_bytes(b"retained reader")
            attach_head(reader, component, root / "attached", Progress())
            self.assertEqual((root / "attached/reader.safetensors").read_bytes(), b"retained reader")
            self.assertEqual((component / "head.safetensors").read_bytes(), (root / "attached/punctuation/head.safetensors").read_bytes())
            self.assertFalse((reader / "punctuation").exists())
            (reader / "words.json").write_text('["different"]')
            with self.assertRaisesRegex(ValueError, "exact vocabulary"):
                attach_head(reader, component, root / "bad", Progress())

    def test_registered_operations_validate_and_keep_file_work_off_gpu(self):
        from executor_runtime import validate_manifest
        from executors.punctuation_manifest import operations
        ops = operations()
        validate_manifest({"schema_version": 1, "id": "punctuation", "version": "1", "label": "Punctuation", "description": "Checked adaptation",
                           "image": "example.invalid/runtime@sha256:" + "a" * 64, "families": ["stt"], "operations": ops})
        self.assertEqual([op["resources"]["gpu"] for op in ops], [False, False, True, True, False])
        self.assertTrue(all(op["parameters"]["additionalProperties"] is False for op in ops))


if __name__ == "__main__": unittest.main()

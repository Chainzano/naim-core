"""Check teacher isolation, CTC gradients, compact LM IDs and encoder scope."""
import json
from pathlib import Path
import shutil
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

import torch

from speech_teacher import FORMAT, TeacherDataset, sequence_loss, teacher_collator, teacher_weight
from speech_error_audit import audit
from speech_encoder_training import enable_upper_layers, optimizer_groups
from speech_decoder import beam_path, search_enabled


class LocalTeacherTests(unittest.TestCase):
    def test_whisper_keeps_full_audio_language_and_timestamp_policy(self):
        from unittest.mock import Mock
        from speech_teacher import transcriber
        processor = Mock()
        processor.return_value = SimpleNamespace(input_features=torch.zeros(1, 80, 8), attention_mask=torch.ones(1, 8))
        processor.batch_decode.return_value = ["recognized"]
        model = Mock()
        model.to.return_value = model
        model.eval.return_value = model
        model.config.max_source_positions = 3
        with patch("transformers.AutoProcessor.from_pretrained", return_value=processor) as load_processor, \
             patch("transformers.WhisperForConditionalGeneration.from_pretrained", return_value=model) as load_model:
            recognize = transcriber({"path": "/local/model"}, {"teacher_backend": "whisper"}, torch.device("cpu"))
            self.assertEqual(recognize([0.0] * 16, "ru"), {"text": "recognized"})
            self.assertIs(processor.call_args.kwargs["truncation"], False)
            self.assertEqual(model.generate.call_args.kwargs["language"], "ru")
            self.assertIs(model.generate.call_args.kwargs["return_timestamps"], True)
            self.assertIs(load_processor.call_args.kwargs["local_files_only"], True)
            self.assertIs(load_model.call_args.kwargs["local_files_only"], True)
            processor.return_value.input_features = torch.zeros(1, 80, 2)
            recognize([0.0] * 4, "en")
            self.assertIs(model.generate.call_args.kwargs["return_timestamps"], False)
            transcriber({"path": "/local/model"}, {"teacher_backend": "whisper", "return_timestamps": True}, torch.device("cpu"))([0.0], "en")
            self.assertIs(model.generate.call_args.kwargs["return_timestamps"], True)

    def test_missing_v1_tokenizer_cannot_trigger_an_inference_download(self):
        from unittest.mock import Mock
        import sys
        from speech_teacher import transcriber
        upstream = SimpleNamespace(load_model=Mock())
        with tempfile.TemporaryDirectory() as temp, patch.dict(sys.modules, {"gigaam": upstream}):
            (Path(temp) / "v1_rnnt.ckpt").touch()
            with self.assertRaisesRegex(ValueError, "local GigaAM tokenizer"):
                transcriber({"path": temp}, {"teacher_backend": "gigaam", "teacher_model_name": "v1_rnnt"}, "cpu")
            upstream.load_model.assert_not_called()


class TeacherTransferTests(unittest.TestCase):
    def targets(self, root, rows, **metadata):
        root = Path(root)
        (root / "targets.json").write_text(json.dumps({"format": FORMAT, "complete": True,
            "dataset_id": "dataset", "teacher_model_id": "teacher", "split": "train",
            "languages": ["ru"], "rows": len(rows), **metadata}))
        (root / "targets.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))

    def test_training_targets_keep_gold_labels_and_exclude_unknown_words(self):
        rows = [{"pcm_sha256": str(i) * 64, "sha256": "a" * 64, "language": "ru"} for i in range(3)]
        samples = [{"labels": [9]} for _ in rows]
        targets = [{**row, "source_sha256": row["sha256"], "text": text}
                   for row, text in zip(rows, ["привет мир", "неизвестное", ""])]
        vocabulary = SimpleNamespace(decoder="word_embeddings", ids={"привет": 1, "мир": 2}, encode=lambda text: [1, 2])
        with tempfile.TemporaryDirectory() as temp:
            self.targets(temp, targets)
            data = TeacherDataset(samples, rows, vocabulary, temp, "dataset")
            self.assertEqual(data.summary["counts"], {"usable": 1, "unknown_word": 1, "empty_target": 1})
            batch = teacher_collator(lambda items: {"labels": [item["labels"] for item in items]})([data[i] for i in range(3)])
            self.assertEqual(batch["labels"], [[9], [9], [9]])
            self.assertEqual(batch["teacher_labels"].tolist(), [[1, 2], [-100, -100], [-100, -100]])
            self.assertEqual(samples, [{"labels": [9]}] * 3)
            with self.assertRaisesRegex(ValueError, "exact training dataset"):
                TeacherDataset(samples, rows, vocabulary, temp, "other")
            self.targets(temp, targets, split="test")
            with self.assertRaisesRegex(ValueError, "training dataset"):
                TeacherDataset(samples, rows, vocabulary, temp, "dataset")

    def test_teacher_cannot_add_a_recording_outside_train_or_change_file_identity(self):
        row = {"pcm_sha256": "b" * 64, "source_sha256": "a" * 64, "language": "ru", "text": "да"}
        vocabulary = SimpleNamespace(decoder="word_embeddings", ids={"да": 1}, encode=lambda text: [1])
        with tempfile.TemporaryDirectory() as temp:
            self.targets(temp, [row])
            with self.assertRaisesRegex(ValueError, "outside the training"):
                TeacherDataset([{}], [{"pcm_sha256": "c" * 64}], vocabulary, temp, "dataset")
            with self.assertRaisesRegex(ValueError, "differs"):
                TeacherDataset([{}], [{"pcm_sha256": "b" * 64, "sha256": "d" * 64, "language": "ru"}], vocabulary, temp, "dataset")
            self.targets(temp, [row, row])
            with self.assertRaisesRegex(ValueError, "distinct"):
                TeacherDataset([{}], [{"pcm_sha256": "b" * 64}], vocabulary, temp, "dataset")

    def test_ctc_teacher_loss_learns_without_gradient_on_unselected_audio(self):
        logits = torch.nn.Parameter(torch.zeros(3, 5, 4))
        output = {"logits": logits, "frame_lengths": torch.tensor([5, 5, 1])}
        labels = torch.tensor([[1, 2], [-100, -100], [1, 1]])
        initial = sequence_loss(output, labels).item()
        optimizer = torch.optim.SGD([logits], lr=.5)
        for _ in range(12):
            optimizer.zero_grad()
            sequence_loss(output, labels).backward()
            self.assertTrue(torch.equal(logits.grad[1:], torch.zeros_like(logits.grad[1:])))
            optimizer.step()
        self.assertLess(sequence_loss(output, labels).item(), initial)
        self.assertEqual(sequence_loss(output, torch.full_like(labels, -100)).item(), 0)
        for value in [True, float("nan"), -1, 11]:
            with self.assertRaises(ValueError):
                teacher_weight({"teacher_loss_weight": value})


class ErrorAndEncoderTests(unittest.TestCase):
    def test_error_report_keeps_edits_and_unknown_speaker_counts(self):
        measured = {"complete": True, "scoring_identity": "fixed", "records": [
            {"pcm_sha256": "a", "language": "ru", "subset": "crowd", "reference": "я люблю чай", "hypothesis": "я люблю кофе", "audio_seconds": 2},
            {"pcm_sha256": "b", "language": "en", "subset": "read", "reference": "one two", "hypothesis": "", "audio_seconds": 11, "speaker_id": "speaker"}]}
        result = audit(measured)
        ru = next(row for row in result["evaluation"]["groups"] if row["group"] == "language" and row["language"] == "ru")
        self.assertEqual(ru["substitutions"], 1)
        self.assertEqual(ru["unknown_speaker"], 1)
        self.assertAlmostEqual(ru["wer"], 1 / 3)
        self.assertEqual(result["evaluation"]["common_edits"]["ru"][0]["reference"], "чай")
        measured["records"].append(measured["records"][0])
        with self.assertRaisesRegex(ValueError, "repeated PCM"):
            audit(measured)

    def test_only_upper_encoder_layers_train_at_their_own_rate(self):
        model = torch.nn.Module()
        model.encoder = torch.nn.Module()
        model.encoder.layers = torch.nn.ModuleList([torch.nn.Linear(2, 2) for _ in range(4)])
        model.reader = torch.nn.Linear(2, 2)
        model.encoder.requires_grad_(False)
        enable_upper_layers(model.encoder, {"trainable_encoder_layers": 2})
        self.assertFalse(any(parameter.requires_grad for parameter in model.encoder.layers[0].parameters()))
        self.assertTrue(all(parameter.requires_grad for parameter in model.encoder.layers[-1].parameters()))
        groups = optimizer_groups(model, {name for name, _ in model.named_parameters() if name.endswith("weight")}, 1e-6, 1e-7, .01)
        rates = {id(parameter): group["lr"] for group in groups for parameter in group["params"]}
        self.assertEqual(len(rates), sum(parameter.requires_grad for parameter in model.parameters()))
        for name, parameter in model.named_parameters():
            if parameter.requires_grad:
                self.assertEqual(rates[id(parameter)], 1e-7 if name.startswith("encoder.") else 1e-6)
        with self.assertRaises(ValueError):
            enable_upper_layers(model.encoder, {"trainable_encoder_layers": 5})

    def test_small_encoder_updates_survive_low_precision_loading(self):
        for dtype in [torch.bfloat16, torch.float16]:
            with self.subTest(dtype=dtype):
                model = torch.nn.Module()
                model.encoder = torch.nn.Module()
                model.encoder.layers = torch.nn.ModuleList([
                    torch.nn.Linear(4, 4, bias=False) for _ in range(3)])
                model.encoder.to(dtype=dtype).requires_grad_(False)
                model.reader = torch.nn.Linear(4, 4)
                for parameter in model.encoder.parameters():
                    torch.nn.init.constant_(parameter, .01)
                frozen = model.encoder.layers[0].weight.detach().clone()
                enable_upper_layers(model.encoder, {"trainable_encoder_layers": 2})
                self.assertEqual(model.encoder.layers[0].weight.dtype, dtype)
                self.assertEqual(model.encoder.layers[-1].weight.dtype, torch.float32)
                parameter = model.encoder.layers[-1].weight
                before = parameter.detach().clone()
                with torch.autocast("cpu", dtype=torch.bfloat16):
                    hidden = torch.ones(1, 4, dtype=dtype)
                    for layer in model.encoder.layers:
                        hidden = layer(hidden)
                    model.reader(hidden).float().square().mean().backward()
                self.assertEqual(parameter.grad.dtype, torch.float32)
                self.assertGreater(parameter.grad.abs().sum().item(), 0)
                self.assertIsNone(model.encoder.layers[0].weight.grad)
                groups = optimizer_groups(model, set(), 1e-6, 1e-7, .01)
                optimizer = torch.optim.AdamW(groups)
                for _ in range(100):
                    optimizer.zero_grad(set_to_none=True)
                    parameter.grad = torch.full_like(parameter, .001)
                    optimizer.step()
                self.assertTrue(torch.all(parameter.detach() != before))
                self.assertTrue(torch.equal(model.encoder.layers[0].weight, frozen))
                self.assertFalse(model.encoder.layers[0].weight.requires_grad)


@unittest.skipUnless(shutil.which("lmplz") and shutil.which("build_binary"), "requires the speech runtime's KenLM builder")
class KenLMIntegrationTests(unittest.TestCase):
    def test_training_only_lm_changes_ambiguous_word_and_keeps_language_scope(self):
        import kenlm
        from speech_language_model import checked_model, main
        from executor_sdk import checksum
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            data, package, output = [root / name for name in ["data", "package", "output"]]
            for directory in [data, package, output]: directory.mkdir()
            rows = [{"language": "ru", "text": text} for text in [*["я люблю чай"] * 100, *["я люблю кофе"] * 5]]
            (data / "train.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
            (data / "test.jsonl").write_text(json.dumps({"language": "ru", "text": "секретное слово"}) + "\n")
            words = ["<unk>", "я", "люблю", "чай", "кофе"]
            (package / "words.json").write_text(json.dumps(words))
            value = {"inputs": {"dataset": {"path": str(data), "sha256": "dataset"}, "model": {"path": str(package)}},
                     "parameters": {"language": "ru", "order": 3}, "output_root": str(output)}
            results = []
            with patch("executor_sdk.request", return_value=value), patch("executor_sdk.result", side_effect=results.append), \
                    patch("executor_sdk.emit"), \
                    patch("executors.framework_support.checked_input", side_effect=lambda request, name: request["inputs"][name]), \
                    patch("executors.speech_inputs.stopped", return_value=False), \
                    patch("executor_sdk.stopped", return_value=False):
                main()
            lmroot = Path(results[0]["model"]["path"])
            self.assertNotIn("секретное", kenlm.Model(str(lmroot / "model.binary")))
            shutil.copytree(lmroot, package / "language_model")
            config = {"ctc_search": "flashlight", "ctc_lm_path": "language_model/model.binary", "ctc_lm_sha256": checksum(lmroot / "model.binary"),
                      "ctc_lm_language": "ru", "ctc_lm_weight": 1, "ctc_beam_size": 8, "ctc_beam_tokens": 5}
            language_model = checked_model(package, config)
            vocabulary = SimpleNamespace(words=words, size=6, decoder="word_embeddings")
            logits = torch.full((5, 6), -15.)
            logits[0, 2] = logits[1, 0] = logits[2, 3] = logits[3, 0] = logits[4, 5] = 2
            logits[4, 4] = 1.9
            greedy = beam_path(logits, 0, {"ctc_beam_size": 8, "ctc_beam_tokens": 5}).tolist()
            selected = beam_path(logits, 0, config, vocabulary, language_model).tolist()
            self.assertIn(5, greedy)
            self.assertIn(4, selected)
            self.assertNotIn(5, selected)
            for frame_tokens, expected in [([4, 4, 0, 4], [4, 4]), ([2, 0, 4], [2, 4]),
                                           ([0, 0, 0], [])]:
                confident = torch.full((len(frame_tokens), 6), -1000.)
                for frame, token in enumerate(frame_tokens):
                    confident[frame, token] = 0.
                path = beam_path(confident, 0, {**config, "ctc_beam_tokens": 1},
                                 vocabulary, language_model).tolist()
                collapsed = [token for index, token in enumerate(path)
                             if token and (index == 0 or path[index - 1] != token)]
                self.assertEqual(collapsed, expected)
            self.assertTrue(search_enabled(config, "ru"))
            self.assertFalse(search_enabled(config, "en"))
            self.assertFalse(search_enabled(config, "auto"))
            (package / "words.json").write_text('["changed"]')
            with self.assertRaisesRegex(ValueError, "vocabulary"):
                checked_model(package, config)


if __name__ == "__main__":
    unittest.main()

"""Check bounded alternatives, CTC chunk semantics and diagnostic-only reports."""
from contextlib import nullcontext
import copy
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

import numpy as np
import torch

from speech_decoder import beam_hypotheses, beam_path, combine_paths, probe_options
from speech_decoder_audit import inspect_rows, main, score_record, select_rows, summarize


class DecoderAuditTests(unittest.TestCase):
    def test_real_beam_retains_scored_alternatives_and_standard_best_path(self):
        from audio_ctc import Vocabulary
        vocabulary = object.__new__(Vocabulary)
        vocabulary.decoder, vocabulary.words = "word_embeddings", ["чай", "кофе"]
        logits = torch.tensor([[0., 4., 3.8], [4., 0., 0.], [0., 4., 3.8]])
        settings = {"ctc_beam_size": 8, "ctc_beam_tokens": 2}
        choices = beam_hypotheses(logits, 0, settings, count=8)
        self.assertGreater(len(choices), 1)
        self.assertEqual(choices[0]["tokens"], beam_path(logits, 0, settings).tolist())
        self.assertEqual(vocabulary.decode(choices[0]["tokens"]), "чай чай")
        texts = {vocabulary.decode(row["tokens"]) for row in choices}
        self.assertTrue(any("кофе" in text for text in texts))
        self.assertTrue(all(np.isfinite(row["score"]) for row in choices))
        self.assertEqual(beam_hypotheses(torch.empty(0, 3), 0, {}), [{"tokens": [], "score": 0}])

    def test_chunk_combinations_keep_blanks_and_are_bounded(self):
        from audio_ctc import Vocabulary
        vocabulary = object.__new__(Vocabulary)
        vocabulary.decoder, vocabulary.words = "word_embeddings", ["чай", "кофе"]
        previous = [{"tokens": [1, 0], "score": 3}, {"tokens": [2], "score": 1}]
        current = [{"tokens": [1], "score": 2}, {"tokens": [2], "score": 0}]
        combined = combine_paths(previous, current, 2)
        self.assertEqual(len(combined), 2)
        self.assertEqual(combined[0], {"tokens": [1, 0, 1], "score": 5})
        self.assertEqual(vocabulary.decode(combined[0]["tokens"]), "чай чай")
        self.assertEqual(vocabulary.decode([1, 1]), "чай")
        self.assertLessEqual(sum(len(row["tokens"]) for row in combined), 6)

    def test_confident_blank_and_single_frame_search_return_finite_available_paths(self):
        for logits in [torch.tensor([[0., -float("inf"), -float("inf")]]),
                       torch.tensor([[0., 4., 3.8]])]:
            choices = beam_hypotheses(logits, 0, {"ctc_beam_size": 8, "ctc_beam_tokens": 2}, count=8)
            self.assertTrue(choices)
            self.assertTrue(all(np.isfinite(row["score"]) for row in choices))

    def test_registered_action_uses_only_development_and_has_no_elapsed_limit(self):
        from executor_runtime import validate_manifest
        from executors.speech_manifest import build
        text = Path(__file__).resolve().parents[2].joinpath("controller/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(text[text.index("(") + 1:text.rindex(")CATALOG")])
        manifest = build("example.invalid/runtime@sha256:" + "a" * 64, catalogue)
        validate_manifest(manifest)
        operation = next(item for item in manifest["operations"] if item["id"] == "decoder_audit")
        self.assertEqual(next(port for port in operation["inputs"] if port["key"] == "dataset")["splits"], ["validation"])
        self.assertTrue(operation["resources"]["gpu"])
        self.assertEqual(operation["category"], "evaluate")
        self.assertNotIn("max_minutes", operation["parameters"]["properties"])
        self.assertTrue(all(field["description"] for field in operation["parameters"]["properties"].values()))

    def test_oracle_is_word_weighted_and_can_keep_production(self):
        first = score_record("чай", "кофе", [{"text": "Чай!", "score": -1}])
        second = score_record("один два три четыре", "один два три четыре", [{"text": "один", "score": 100}])
        self.assertEqual(first["oracle_index"], 1)
        self.assertEqual(second["oracle_index"], 0)
        records = [{**row, "chunks": 1, "source_audio_valid": True} for row in [first, second]]
        report = summarize(records)
        self.assertEqual(report["production_wer"], .2)
        self.assertEqual(report["oracle_wer"], 0)
        self.assertEqual(report["recoverable_word_errors"], 1)
        # Keep ё and е distinct under the shared scoring rules.
        different = score_record("ёлка", "елка", [{"text": "елка", "score": 0}])
        self.assertEqual(different["oracle_errors"], 1)

    def test_search_settings_and_language_coverage_reject_partial_requests(self):
        for values in [{"n_best": True}, {"n_best": 9, "ctc_beam_size": 8}, {"n_best": 33},
                       {"ctc_beam_tokens": 0}, {"ctc_beam_threshold": float("nan")}, {"extra": 1}]:
            with self.assertRaises(ValueError):
                probe_options(values)
        for count in [0, True, 129]:
            with self.assertRaises(ValueError):
                beam_hypotheses(torch.empty(0, 3), 0, {}, count=count)
        rows = [{"language": "ru"}, {"language": "en"}]
        self.assertEqual(select_rows(rows, ["ru"]), rows[:1])
        for languages in [["de"], ["ru", "ru"], [None], [[]], "ru"]:
            with self.assertRaises(ValueError):
                select_rows(rows, languages)
        with self.assertRaises(ValueError):
            select_rows([], [])

    def test_invalid_audio_keeps_the_reference_and_cancellation_does_not_complete(self):
        rows = [{"audio_path": "empty.wav", "text": "привет мир", "language": "ru"}]
        transcribe = Mock()
        report = inspect_rows(rows, transcribe, {}, audio_reader=lambda path: np.empty(0, dtype=np.float32))
        transcribe.assert_not_called()
        self.assertEqual(report["overall"]["production_wer"], 1)
        self.assertEqual(report["overall"]["oracle_wer"], 1)
        self.assertEqual(report["overall"]["invalid_source_audio"], 1)
        with self.assertRaises(InterruptedError):
            inspect_rows(rows, transcribe, {}, SimpleNamespace(should_stop=lambda: True))
        for reference, alternatives in [("", [{"text": "", "score": 0}]),
                                         ("слово", [{"text": "слово", "score": float("nan")}]),
                                         ("слово", []), ("слово", [None])]:
            with self.assertRaises(ValueError):
                score_record(reference, "", alternatives)

    @staticmethod
    def engine():
        from asr_server import SpeechEngine
        from audio_ctc import Vocabulary
        engine = object.__new__(SpeechEngine)
        import threading
        engine.lock, engine.punctuator, engine.language_model = threading.Lock(), None, None
        engine.config = {"decoder": "word_embeddings", "chunk_seconds": .2, "overlap_seconds": .05}
        engine.vocabulary = object.__new__(Vocabulary)
        engine.vocabulary.decoder, engine.vocabulary.words = "word_embeddings", ["чай", "кофе"]
        engine.extractor = SimpleNamespace(frame_length=400)
        engine.frontend = lambda audio: {"input_features": None, "input_features_mask": None}
        engine.model = lambda **values: {"logits": torch.tensor([[[0., 4., 3.8], [0., 4., 3.8]]]), "frame_lengths": torch.tensor([2])}
        return engine

    def test_probe_keeps_normal_transcription_and_does_not_mutate_decoder(self):
        engine = self.engine()
        before = copy.deepcopy(engine.config)
        audio = np.full(3200, .1, dtype=np.float32)
        with patch("torch.autocast", return_value=nullcontext()), patch.dict("os.environ", {"VOICE_LISTENER_WAKE_PHRASE": "", "NAIM_VOICE_LISTENER_WAKE_PHRASE": ""}):
            ordinary = engine.transcribe(audio, "ru")
            inspected = engine.transcribe(audio, "ru", decoder_probe={"n_best": 4, "ctc_beam_size": 4})
        for key in set(ordinary) - {"duration_ms", "request_id"}:
            self.assertEqual(ordinary[key], inspected[key], key)
        self.assertNotIn("_decoder_probe", ordinary)
        self.assertEqual(inspected["_decoder_probe"]["chunks"], 2)
        self.assertLessEqual(len(inspected["_decoder_probe"]["hypotheses"]), 4)
        self.assertEqual(engine.config, before)

    def test_probe_does_not_apply_a_russian_language_model_to_english(self):
        engine = self.engine()
        engine.config.update(ctc_search="flashlight", ctc_lm_path="language_model/model.binary", ctc_lm_language="ru", ctc_lm_weight=.2)
        engine.language_model = object()
        before = copy.deepcopy(engine.config)
        with patch("torch.autocast", return_value=nullcontext()), \
                patch("speech_decoder.beam_hypotheses", return_value=[{"tokens": [1], "score": 0}]) as decode:
            engine.transcribe(np.full(1600, .1, dtype=np.float32), "en", decoder_probe={})
        self.assertTrue(decode.called)
        self.assertNotIn("ctc_lm_path", decode.call_args.args[2])
        self.assertIsNone(decode.call_args.args[4])
        self.assertEqual(engine.config, before)

    def test_entrypoint_reads_only_validation_and_never_accepts_an_oracle_result(self):
        import soundfile as sf
        from executors.acceptance import evaluate
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            data, model, output = [root / name for name in ["data", "model", "output"]]
            for path in [data, model, output]:
                path.mkdir()
            sf.write(data / "sample.wav", np.full(1600, .1, dtype=np.float32), 16000)
            row = {"audio_path": "sample.wav", "text": "привет", "language": "ru", "duration_seconds": .1}
            (data / "validation.jsonl").write_text(json.dumps(row) + "\n")
            (data / "train.jsonl").write_text("invalid training data must not be read")
            (data / "test.jsonl").write_text("invalid final data must not be read")
            (model / "asr-config.json").write_text('{"decoder":"word_embeddings"}')
            value = {"job_id": "inspection", "assignment_id": 1, "operation": "decoder_audit", "output_root": str(output),
                     "parameters": {"languages": ["ru"]}, "resources": {"gpu_ids": ["0"], "image": "pinned"},
                     "inputs": {"dataset": {"path": str(data), "sha256": "data-id", "format": "naim-speech-dataset-v1"},
                                "model": {"path": str(model), "sha256": "model-id"}}}
            def transcribe(audio, language, *, decoder_probe):
                return {"text": "ошибка", "_decoder_probe": {"options": decoder_probe, "chunks": 1,
                        "hypotheses": [{"text": "привет", "score": 0}]}}
            reports = []
            with patch.dict("os.environ", {"NAIM_EXECUTOR_NODE": "node"}), \
                    patch("executor_sdk.request", return_value=value), patch("executor_sdk.result", side_effect=reports.append), \
                    patch("executors.framework_support.checked_input", side_effect=lambda request, key: request["inputs"][key]), \
                    patch("executors.framework_support.cuda"), patch("asr_server.SpeechEngine", return_value=SimpleNamespace(config={}, transcribe=transcribe)), \
                    patch("executors.framework_support.FrameworkProgress", return_value=SimpleNamespace(should_stop=lambda: False, emit=lambda *args, **kwargs: None)):
                main()
            report = reports[0]["report"]
            self.assertEqual(report["split"], "validation")
            self.assertEqual(report["evaluation"]["overall"]["production_wer"], 1)
            self.assertEqual(report["evaluation"]["overall"]["oracle_wer"], 0)
            self.assertFalse(report["acceptance_eligible"])
            self.assertEqual(report["candidate_id"], "model-id")
            self.assertEqual(report["hardware"], {"node_name": "node", "gpu_ids": ["0"]})
            self.assertEqual(reports[0]["hypotheses"]["format"], "speech-decoder-hypotheses-v1")
            device = {"complete": True, "candidate_id": "model-id", "passed": True, "load_verified": True}
            decision = evaluate({"sha256": "model-id"}, {"quality": report, "device": device},
                {"limits": [{"input": "quality", "metric": "evaluation.overall.oracle_wer", "operator": "lte", "target": 1}]})
            self.assertFalse(decision["passed"])


if __name__ == "__main__":
    unittest.main()

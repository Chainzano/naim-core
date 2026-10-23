"""Check language calibration, quality gates and immutable comparison identity."""
import copy
import json
from pathlib import Path
import tempfile
import unittest

from calibration_resume import identity
from speech_candidate_calibration import computation_identity
from speech_diagnostics import blank_bias, validate_options
from speech_calibration import compare_biases, select_calibration
from speech_quality import compare, error_summary


class QualityTests(unittest.TestCase):
    def test_subword_warm_start_keeps_body_and_initializes_a_new_head(self):
        import torch
        from safetensors.torch import save_file
        from audio_ctc import initialize_reader
        with tempfile.TemporaryDirectory() as temp:
            model = torch.nn.Module()
            model.reader = torch.nn.Linear(3, 4)
            model.head = torch.nn.Linear(4, 8)
            before = model.head.weight.detach().clone()
            path = Path(temp) / "reader.safetensors"
            save_file({"reader.weight": torch.ones(4, 3), "reader.bias": torch.ones(4),
                       "head.weight": torch.zeros(2, 4), "head.bias": torch.zeros(2)}, path)
            initialize_reader(model, path, {"reader_initialization": "body", "decoder": "subword"})
            self.assertTrue(torch.equal(model.reader.weight, torch.ones(4, 3)))
            self.assertTrue(torch.equal(model.head.weight, before))
            with self.assertRaises(ValueError):
                initialize_reader(model, path, {"reader_initialization": "body", "decoder": "word_embeddings"})

    def test_bounded_beam_preserves_ctc_blank_and_repeat_semantics(self):
        import torch
        from speech_decoder import beam_path
        from audio_ctc import Vocabulary
        logits = torch.tensor([[0., 12., 0.], [0., 12., 0.], [12., 0., 0.], [0., 0., 12.], [0., 0., 12.]])
        path = beam_path(logits, 0, {"ctc_beam_size": 8, "ctc_beam_tokens": 2})
        vocabulary = object.__new__(Vocabulary)
        vocabulary.decoder = "word_embeddings"; vocabulary.words = ["hello", "world"]
        self.assertEqual(vocabulary.decode(path.tolist()), "hello world")
        self.assertEqual(beam_path(torch.empty(0, 3), 0, {}).numel(), 0)

    def test_performance_pairs_reject_partial_or_invalid_results(self):
        from speech_performance import summarize_pairs
        pairs = [{"baseline": [1, 2], "candidate": [1.25, 2.5]} for _ in range(5)]
        self.assertEqual(summarize_pairs(pairs), {"rtf_ratio": 1.25, "latency_p95_ratio": 1.25})
        for broken in [[{"baseline": [1]}], [{"baseline": [1], "candidate": [0]}]]:
            with self.assertRaises(ValueError): summarize_pairs(broken)

    def test_language_offsets_keep_joint_fallback(self):
        config = {"ctc_blank_logit_bias": -.25, "ctc_blank_logit_bias_by_language": {"en": 0, "ru": -.75}}
        validate_options(config)
        for language, expected in [("ru", -.75), ("en-US", 0), ("auto", -.25), ("mul", -.25), ("de", -.25)]:
            self.assertEqual(blank_bias(config, language), expected)
        for invalid in [{"auto": 0}, {"ru": float("nan")}, {"en": True}]:
            with self.assertRaises(ValueError): validate_options({"ctc_blank_logit_bias_by_language": invalid})

    def test_languages_choose_different_offsets_without_test_data(self):
        rows = [{"language": "en", "subset": "en-dev", "reference": "hello world"},
                {"language": "ru", "subset": "ru-dev", "reference": "привет мир"}]
        records = {0: [{**rows[0], "hypothesis": "hello world"}, {**rows[1], "hypothesis": "привет"}],
                   -1: [{**rows[0], "hypothesis": "hello world world"}, {**rows[1], "hypothesis": "привет мир"}]}
        candidates, chosen = compare_biases(records, ["en-dev", "ru-dev"], {"retention_limits": {"en-dev": 0}})
        winner = select_calibration(candidates)
        self.assertEqual(winner["language_biases"], {"en": 0, "ru": -1})
        self.assertEqual(winner["evaluation"]["hard_wer"], 0)
        self.assertEqual([row["hypothesis"] for row in chosen], ["hello world", "привет мир"])

    def test_recovery_keeps_computation_but_drops_attempt_identity(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); model = root / "model"; model.mkdir()
            (model / "reader.safetensors").write_bytes(b"weights")
            source = root / "validation.jsonl"; source.write_text("recording")
            snapshot = root / "snapshot"; snapshot.write_bytes(b"reader")
            job = {"base_model_path": str(model), "dataset_source": str(source), "training_config": {
                "gpu_lease_id": "old", "training_image": "image@sha256:abc", "blank_bias_candidates": [0, -1],
                "calibration_checkpoints": [{"label": "step-1", "step": 1, "path": str(snapshot), "job_id": "old-job"}]}}
            key = identity(job)
            second = copy.deepcopy(job); second["job_id"] = "new-job"; second["output_root"] = "elsewhere"
            second["training_config"].update(gpu_lease_id="new", gpu_budget_hours=24, calibration_resume_root="old-root")
            second["training_config"].update(validation_source="new/validation.jsonl", dataset_root="new/data",
                                             initial_reader_path="new/model", vocabulary_root="new/model")
            second["training_config"]["calibration_checkpoints"][0]["job_id"] = "new-job"
            self.assertEqual(identity(second), key)
            second["training_config"]["blank_bias_candidates"].append(.5)
            self.assertNotEqual(identity(second), key)
            source.write_text("different recording")
            self.assertNotEqual(identity(job), key)

    def test_duplicate_reader_requires_same_encoder_vocabulary_and_frontend(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            for name in ["reader.safetensors", "words.json", "preprocessor_config.json", "encoder.safetensors"]:
                (root / name).write_bytes(name.encode())
            config = root / "asr-config.json"; config.write_text('{"decoder":"word_embeddings","ctc_blank_logit_bias":0}')
            key = computation_identity(root)
            config.write_text('{"decoder":"word_embeddings","ctc_blank_logit_bias":-0.25}')
            (root / "provenance").mkdir(); (root / "provenance/run.json").write_text('different producer')
            self.assertEqual(computation_identity(root), key)
            for name in ["words.json", "preprocessor_config.json", "encoder.safetensors"]:
                (root / name).write_bytes(b"changed")
                self.assertNotEqual(computation_identity(root), key)
                (root / name).write_bytes(name.encode())

    def test_comparison_is_bound_to_coverage_and_has_fraction_units(self):
        base = {"complete": True, "passed": True, "candidate_id": "before", "dataset_manifest_sha256": "data", "split": "test",
                "load_verified": True, "evaluation": {"rows": 2, "scoring_identity": "records-and-normalizer", "languages": {
                    "en": {"clips": 1, "wer": .1}, "ru": {"clips": 1, "wer": .3}}}}
        candidate = copy.deepcopy(base); candidate["candidate_id"] = "after"
        candidate["evaluation"]["languages"]["en"]["wer"] = .102
        candidate["evaluation"]["languages"]["ru"]["wer"] = .24
        report = compare(base, candidate)
        self.assertAlmostEqual(report["evaluation"]["balanced_candidate_wer"], .171)
        self.assertAlmostEqual(report["evaluation"]["balanced_baseline_wer"], .2)
        self.assertAlmostEqual(report["evaluation"]["languages"]["en"]["wer_delta"], .002)
        self.assertAlmostEqual(report["evaluation"]["languages"]["ru"]["relative_wer_reduction"], .2)
        for key, value in [("rows", 1), ("scoring_identity", "other")]:
            broken = copy.deepcopy(candidate); broken["evaluation"][key] = value
            with self.assertRaises(ValueError): compare(base, broken)
        broken = copy.deepcopy(candidate); broken["complete"] = False
        with self.assertRaises(ValueError): compare(base, broken)

    def test_error_report_counts_unknown_reference_errors_once(self):
        report = error_summary([{"language": "ru", "subset": "dev", "reference": "привет москва 42", "hypothesis": "привет город"}], {"привет"})
        self.assertEqual(report[0]["oov_words"], 2)
        self.assertEqual(report[0]["oov_word_errors"], 2)


if __name__ == "__main__":
    unittest.main()

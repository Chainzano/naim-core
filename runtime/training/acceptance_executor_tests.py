"""Check that measured goals differ from invalid acceptance evidence."""
import unittest
from pathlib import Path
import tempfile
from unittest.mock import patch

from executors.acceptance import evaluate


class AcceptanceTests(unittest.TestCase):
    def test_calibration_keeps_profile_experimental_even_with_passing_reports(self):
        from executors.framework_support import evaluation, model_output
        from executor_sdk import artifact
        value = {"operation": "calibrate", "parameters": {},
                 "inputs": {"model": {"profile_only": True}},
                 "resources": {"image": "test-runtime"}}
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            source = root / "source"; source.mkdir()
            (source / "reader-weights").write_bytes(b"profile-reader")
            output = root / "output"; output.mkdir()
            value["output_root"] = str(output)
            value["inputs"]["model"] = artifact("model", source, profile_only=True)
            for name in ["calibrated", "trained"]:
                target = output / name; target.mkdir()
                (target / "reader-weights").write_bytes(b"profile-reader")
            with patch("torch.cuda.max_memory_allocated", return_value=0):
                model = model_output(value, output / "calibrated", "stt", "test-reader")
                trained = model_output({**value, "operation": "train"}, output / "trained", "stt", "test-reader")
            self.assertTrue(model["profile_only"])
            self.assertFalse(trained["profile_only"])
            quality = evaluation(value, model, {"sha256": "data"}, "test", {"wer": .01},
                                 passed=True, load_verified=True)
            self.assertFalse(quality["acceptance_eligible"])
            policy = {"limits": [{"input": "quality", "metric": "evaluation.wer", "operator": "lte", "target": .1}]}
            for report in [quality, {**quality, "acceptance_eligible": True}]:
                checked = evaluate(model, {"quality": report, "device": report}, policy)
                self.assertEqual(checked["status"], "experimental")
                self.assertFalse(checked["automatic_selection_eligible"])
                self.assertIn("model is a resource profile", " ".join(checked["reasons"]))

    def test_quality_failure_saves_experimental_but_bad_evidence_is_an_error(self):
        model = {"sha256": "model-a", "workflow_result_id": "result-a"}
        quality = {"complete": True, "candidate_id": "model-a", "evaluation": {"wer": .2, "rows": 1},
                   "passed": True, "evidence_version": 2, "split": "test", "dataset_manifest_sha256": "data",
                   "coverage": {"source_rows": 1, "evaluated_rows": 1, "sampled": False, "overlap_rows": 0}}
        device = {"complete": True, "candidate_id": "model-a", "load_verified": True, "passed": True,
                  "node_name": "cuda", "gpu_ids": ["0"], "evidence_version": 2}
        policy = {"limits": [{"input": "quality", "metric": "evaluation.wer", "operator": "lte", "target": .1}]}
        result = evaluate(model, {"quality": quality, "device": device}, policy)
        self.assertTrue(result["complete"])
        self.assertFalse(result["passed"])
        self.assertEqual(result["status"], "experimental")
        self.assertTrue(result["reasons"])
        quality["evaluation"]["wer"] = .05
        self.assertEqual(evaluate(model, {"quality": quality, "device": device}, policy)["status"], "accepted")
        self.assertEqual(evaluate(model, {"quality": quality}, policy)["status"], "experimental")
        profiled = {**quality, "acceptance_eligible": False}
        self.assertEqual(evaluate(model, {"quality": profiled, "device": device}, policy)["status"], "experimental")
        quality["candidate_id"] = "model-b"
        with self.assertRaisesRegex(ValueError, "different model"):
            evaluate(model, {"quality": quality, "device": device}, policy)

    def test_partial_and_nonfinite_results_cannot_be_saved_as_complete(self):
        model = {"sha256": "model-a"}
        policy = {"limits": [{"input": "quality", "metric": "wer", "operator": "lte", "target": .1}]}
        for quality in [{"complete": False, "candidate_id": "model-a", "wer": .01},
                        {"complete": True, "candidate_id": "model-a", "wer": float("nan")}]:
            with self.assertRaises(ValueError):
                evaluate(model, {"quality": quality}, policy)


if __name__ == "__main__":
    unittest.main()

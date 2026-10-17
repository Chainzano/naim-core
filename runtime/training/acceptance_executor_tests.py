"""Check that measured goals differ from invalid acceptance evidence."""
import unittest

from executors.acceptance import evaluate


class AcceptanceTests(unittest.TestCase):
    def test_quality_failure_saves_experimental_but_bad_evidence_is_an_error(self):
        model = {"sha256": "model-a", "workflow_result_id": "result-a"}
        quality = {"complete": True, "candidate_id": "model-a", "evaluation": {"wer": .2}}
        device = {"complete": True, "candidate_id": "model-a", "load_verified": True, "passed": True}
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

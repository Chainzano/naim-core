"""Check measured model selection, source identity and development boundaries."""
import copy
import unittest

from executors.selection import select


class SelectionTests(unittest.TestCase):
    def candidate(self, identity, score, delta=0):
        return {"kind": "report", "complete": True, "passed": True, "candidate_id": identity,
                "dataset_manifest_sha256": "dev-data", "split": "validation",
                "model_source": {"source_stage_id": identity, "source_result_id": identity + "-result", "source_handle": "model"},
                "evaluation": {"error": score, "regression": delta}}

    def device(self, identity, ratio):
        return {"candidate_id": identity, "complete": True, "load_verified": True,
                "passed": True, "evaluation": {"ratio": ratio}}

    def policy(self):
        return {"metric": "evaluation.error", "direction": "minimize", "tie_breaker": "device.evaluation.ratio",
                "constraints": [{"metric": "evaluation.regression", "operator": "lte", "value": .002},
                                {"metric": "device.evaluation.ratio", "operator": "lte", "value": 1.25}]}

    def test_limits_keep_a_reference_when_a_faster_score_is_ineligible(self):
        candidates = [self.candidate("reference", .3), self.candidate("good", .24, .002), self.candidate("slow", .2)]
        devices = [self.device("reference", 1), self.device("good", 1.25), self.device("slow", 1.3)]
        selected = select(candidates, devices, self.policy())
        self.assertEqual(selected["source_stage_id"], "good")
        self.assertEqual(selected["source_result_id"], "good-result")
        self.assertFalse(selected["candidates"][-1]["eligible"])

    def test_equal_quality_prefers_faster_candidate(self):
        result = select([self.candidate("a", .2), self.candidate("b", .2)],
                        [self.device("a", 1.2), self.device("b", 1.1)], self.policy())
        self.assertEqual(result["candidate_id"], "b")

    def test_test_partial_changed_data_and_unbound_results_cannot_select(self):
        candidate = self.candidate("a", .2)
        for key, value in [("split", "test"), ("complete", False), ("model_source", None)]:
            broken = {**candidate, key: value}
            with self.assertRaises(ValueError): select([broken], [self.device("a", 1)], self.policy())
        broken = {**self.candidate("b", .1), "dataset_manifest_sha256": "different"}
        with self.assertRaises(ValueError): select([candidate, broken], [], self.policy())
        for change in [{"complete": False}, {"passed": False}, {"acceptance_eligible": False}]:
            with self.assertRaises(ValueError):
                select([candidate], [{**self.device("a", 1), **change}], self.policy())

    def test_profile_is_retained_as_evidence_but_cannot_win(self):
        profile = {**self.candidate("profile", .01), "acceptance_eligible": False}
        result = select([self.candidate("base", .3), profile],
                        [self.device("base", 1), self.device("profile", 1)], self.policy())
        self.assertEqual(result["candidate_id"], "base")


if __name__ == "__main__":
    unittest.main()

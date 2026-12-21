"""Cross-split checks and acceptance on real prepared local fixtures."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from dataset_preparation import write_prepared
from executors.acceptance import evaluate
from executors.framework_support import evaluation
from executors.search import best, tell


class QualityTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        env = patch.dict(os.environ, NAIM_EXECUTOR_OUTPUT=temp.name, NAIM_EXECUTOR_NODE="cuda-a")
        env.start()
        self.addCleanup(env.stop)
        self.model = dict(sha256="model", quality_dataset_id="data")
        self.policy = dict(target_node="cuda-a", limits=[
            dict(input="quality", metric="evaluation.loss", operator="lte", target=.25)])

    def prepare(self, records, **kwargs):
        params = dict(field_mapping={"text": "text"}, validation_fraction=.1,
                      test_fraction=.1, seed=42, **kwargs)
        rows = {key: [{"text": v} for v in group] for key, group in zip(
            ["train", "validation", "test"], records)}
        root = self.root / str(len(list(self.root.iterdir())))
        meta = write_prepared(rows, params, root, self.root)
        (root / "dataset.json").write_text(json.dumps(meta))
        return root, meta

    def report(self, root, split="test"):
        return evaluation({"resources": {"gpu_ids": ["0"]}}, self.model,
                          dict(sha256="data", path=str(root)), split, dict(loss=.2, rows=1),
                          passed=True, load_verified=True)

    def accepted(self, report):
        return evaluate(self.model, dict(quality=report, device=report),
                        self.policy)["automatic_selection_eligible"]

    def test_require_complete_independent_test(self):
        root, meta = self.prepare(["A", "B", "C"])
        good = self.report(root)
        self.assertTrue(self.accepted(good))
        for change in (dict(node_name="other"), dict(split="train"), dict(split="validation"),
                       dict(evidence_version=1), dict(dataset_manifest_sha256="changed"),
                       dict(coverage={}), dict(evaluation=dict(loss=.2, rows=0))):
            self.assertFalse(self.accepted({**good, **change}), change)
        meta["source_sampling"] = dict(source_counts={"test": 100}, selected_counts={"test": 1})
        (root / "dataset.json").write_text(json.dumps(meta))
        self.assertFalse(self.accepted(self.report(root)))

    def test_split_overlap(self):
        for records in (["A", "B", "B"], ["B", "B", "C"], ["A", "B", "A"]):
            root, meta = self.prepare(records, deduplicate=False)
            self.assertEqual(sum(meta["cross_split_matches"].values()), 1)
            self.assertFalse(self.accepted(self.report(root)))
        root, meta = self.prepare(["AC", "B", "C"])
        self.assertEqual(meta["excluded_training_rows"], 1)
        self.assertTrue(self.accepted(self.report(root)))

    def test_search_does_not_promote_a_failed_trial_or_baseline(self):
        with self.assertRaisesRegex(ValueError, "new search"):
            best(dict(schema_version=1, trials=[]))
        study = dict(schema_version=2, policy=dict(metric="loss", direction="minimize", constraints=[]), trials=[])
        for i, flags in enumerate([{}, dict(passed=False), dict(acceptance_eligible=False),
                                   dict(profile_only=True), dict(calibration={"eligible": False})]):
            study["pending"] = dict(number=i, parameters={})
            candidate = dict(split="validation", complete=True, dataset_id="D", loss=1/(i+1),
                             workflow_stage_id="eval", workflow_result_id=str(i), **flags)
            study = tell(study, candidate)
            self.assertEqual(best(study)["number"], 0)
        self.assertEqual(best(study, candidate)["number"], 0)

    def test_speech_mixture_and_punctuation_coverage(self):
        from executors.quality_evidence import coverage
        for split in ("train", "validation", "test"):
            (self.root / (split + ".jsonl")).write_text(json.dumps({"pcm_sha256": split}))
        data = {"path": str(self.root), "format": "naim-speech-mixture-v1"}
        quality = {"splits": {key: 1 for key in ["train", "validation", "test"]}, "sampled_splits": ["test"]}
        (self.root / "quality.json").write_text(json.dumps(quality))
        self.assertTrue(coverage(data, "test", {"rows": 1})["sampled"])
        data["format"] = "naim-punctuation-data-v1"
        manifest = {"splits": {"test": {"rows": 42}}, "cross_split_matches": {}}
        (self.root / "data-quality.json").write_text(json.dumps(manifest))
        self.assertEqual(coverage(data, "test", {"rows": 42})["source_rows"], 42)


if __name__ == "__main__":
    unittest.main()

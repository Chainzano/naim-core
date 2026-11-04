"""Check training isolation and real edit counts in CPU teacher inspection."""
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from speech_teacher import FORMAT, load_targets
from speech_teacher_audit import audit, main


class TeacherAuditTests(unittest.TestCase):
    def setUp(self):
        self.rows = [{"pcm_sha256": str(i) * 64, "sha256": "a" * 64,
                      "language": "en" if i == 4 else "ru", "dataset_source_name": "source",
                      "text": text} for i, text in enumerate(["да", "да", "да", "да", "yes"])]
        self.targets = {row["pcm_sha256"]: {"pcm_sha256": row["pcm_sha256"],
            "source_sha256": row["sha256"], "language": row["language"], "text": text}
            for row, text in zip(self.rows, ["ДА!", "нет", "нет новое", ""])}
        self.vocabulary = SimpleNamespace(decoder="word_embeddings", ids={"да", "нет"})

    def write_inputs(self, root):
        paths = {key: root / key for key in ["dataset", "teacher_targets", "model"]}
        for path in paths.values():
            path.mkdir()
        (paths["dataset"] / "train.jsonl").write_text("".join(json.dumps(row) + "\n" for row in self.rows))
        (paths["teacher_targets"] / "targets.json").write_text(json.dumps({"format": FORMAT,
            "complete": True, "dataset_id": "dataset-id", "teacher_model_id": "teacher-id",
            "split": "train", "languages": ["ru"], "rows": len(self.targets)}))
        (paths["teacher_targets"] / "targets.jsonl").write_text("".join(json.dumps(row) + "\n" for row in self.targets.values()))
        (paths["model"] / "asr-config.json").write_text('{"decoder":"word_embeddings"}')
        (paths["model"] / "words.json").write_text('["<unk>","да","нет"]')
        return paths

    def test_counts_separate_duplicate_supervision_conflicts_unknown_words_and_missing_targets(self):
        report = audit(self.rows, self.targets, self.vocabulary)
        total = next(row for row in report["evaluation"]["groups"] if row["group"] == "all")
        for name, value in {"training_rows": 5, "targets": 4, "usable": 2,
                            "exact_agreement": 1, "usable_exact_agreement": 1,
                            "unknown_word": 1, "empty_target": 1, "not_selected": 1,
                            "substitutions": 2, "deletions": 1, "insertions": 1,
                            "teacher_wer_against_human_labels": 1.0}.items():
            self.assertEqual(total[name], value, name)
        self.assertFalse(report["acceptance_eligible"])
        self.assertEqual(self.rows[0]["text"], "да")
        self.assertEqual(self.targets[self.rows[0]["pcm_sha256"]]["text"], "ДА!")

    def test_entrypoint_reads_only_training_and_keeps_checked_ids(self):
        with tempfile.TemporaryDirectory() as temp:
            paths = self.write_inputs(Path(temp))
            # A held-out file must neither change target agreement nor supply a target.
            (paths["dataset"] / "test.jsonl").write_text('invalid held-out content')
            value = {"inputs": {key: {"path": str(path), "sha256": key + "-id"}
                                for key, path in paths.items()}}
            reports = []
            with patch("executor_sdk.request", return_value=value), \
                    patch("executor_sdk.result", side_effect=reports.append), \
                    patch("executors.framework_support.checked_input", side_effect=lambda request, key, **kwargs: request["inputs"][key]) as checked, \
                    patch("executors.framework_support.FrameworkProgress") as progress, \
                    patch("executors.speech_inputs.stopped", return_value=False):
                progress.return_value.should_stop.return_value = False
                main()
            report = reports[0]["report"]
            self.assertEqual(report["dataset_manifest_sha256"], "dataset-id")
            self.assertEqual(report["candidate_id"], "model-id")
            self.assertEqual(report["teacher_model_id"], "teacher-id")
            self.assertEqual(report["teacher_targets_id"], "teacher_targets-id")
            self.assertEqual(report["evaluation"]["rows"], 5)
            self.assertEqual({call.args[1] for call in checked.call_args_list}, set(paths))

    def test_audit_rejects_interrupted_or_incomplete_inputs(self):
        with self.assertRaisesRegex(ValueError, "repeated PCM"):
            audit([*self.rows, self.rows[0]], self.targets, self.vocabulary)
        with self.assertRaisesRegex(ValueError, "outside the training"):
            audit(self.rows[1:], self.targets, self.vocabulary)
        with self.assertRaisesRegex(ValueError, "requires training"):
            audit([], {}, self.vocabulary)
        progress = SimpleNamespace(should_stop=lambda: True)
        with self.assertRaises(InterruptedError):
            audit(self.rows, self.targets, self.vocabulary, progress)

    def test_target_loader_rejects_wrong_partition_dataset_and_source_file(self):
        with tempfile.TemporaryDirectory() as temp:
            paths = self.write_inputs(Path(temp))
            path = paths["teacher_targets"]
            _, targets = load_targets(path, "dataset-id", self.rows)
            self.assertEqual(targets, self.targets)
            with self.assertRaisesRegex(ValueError, "exact training dataset"):
                load_targets(path, "other-dataset", self.rows)
            with self.assertRaisesRegex(ValueError, "outside the training"):
                load_targets(path, "dataset-id", self.rows[1:])
            with self.assertRaisesRegex(ValueError, "differs from"):
                load_targets(path, "dataset-id", [{**row, "sha256": "b" * 64} for row in self.rows])
            metadata = json.loads((path / "targets.json").read_text())
            (path / "targets.json").write_text(json.dumps({**metadata, "split": "test"}))
            with self.assertRaisesRegex(ValueError, "training dataset"):
                load_targets(path, "dataset-id", self.rows)


class DevelopmentCoverageTests(unittest.TestCase):
    def test_frequency_groups_preserve_scoring_and_keep_languages_separate(self):
        from speech_error_audit import audit as errors
        measured = {"complete": True, "scoring_identity": "fixed", "records": [
            {"pcm_sha256": "a", "language": "ru", "subset": "source", "reference": "да мир новое",
             "hypothesis": "да нет новое ещё", "audio_seconds": 2},
            {"pcm_sha256": "b", "language": "en", "subset": "other", "reference": "да",
             "hypothesis": "", "audio_seconds": 2}]}
        plain = errors(measured)
        report = errors(measured, [{"language": "ru", "text": "да " * 100 + "мир " * 5}])
        for key, value in plain["evaluation"].items():
            self.assertEqual(report["evaluation"][key], value)
        coverage = report["evaluation"]["training_word_frequency"]
        totals = {(row["language"], row["training_occurrences"]): row for row in coverage if row["subset"] is None}
        self.assertEqual(totals[("ru", "100+")]["reference_errors"], 0)
        self.assertEqual(totals[("ru", "5-19")]["reference_errors"], 1)
        self.assertEqual(totals[("ru", "0")]["reference_errors"], 0)
        self.assertEqual(totals[("en", "0")]["reference_errors"], 1)
        self.assertEqual(sum(row["reference_words"] for row in totals.values()), 4)
        self.assertEqual(sum(row["reference_errors"] for row in totals.values()), 2)


if __name__ == "__main__":
    unittest.main()

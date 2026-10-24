"""Check the GPU-to-CPU boundary and recovery without model computation."""
import copy
import json
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch

from executor_finalization import finalize
from executor_runtime import run
from executor_runtime_tests import manifest
from executor_sdk import artifact
from progress import FinalizationProgress, Progress, atomic_json


class FinalizationTests(unittest.TestCase):
    def test_exported_operator_stop_is_verified_without_repeating_compute(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); job = self.saved_job(root)
            path = root / "reports/assignment-23.json"
            receipt = json.loads(path.read_text()); receipt["stop_reason"] = "operator_stop"
            atomic_json(path, receipt)
            atomic_json(root / "control.json", {"action": "stop", "assignment_id": 23, "reason": "operator_stop"})
            checked = finalize(job)
            self.assertEqual(checked["status"], "stopped")
            self.assertEqual(checked["elapsed_seconds"], receipt["elapsed_seconds"])
            self.assertEqual(checked["result_finalization"]["status"], "verified")

    def test_new_stop_still_cancels_verification_of_a_stopped_export(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); job = self.saved_job(root)
            control = {"action": "stop", "assignment_id": 23, "reason": "operator_stop"}
            atomic_json(root / "control.json", control)
            progress = FinalizationProgress(job, completed_stop_reason="operator_stop")
            self.assertFalse(progress.should_stop())
            atomic_json(root / "control.json", control)
            self.assertTrue(progress.should_stop())
            self.assertTrue(FinalizationProgress(job).should_stop())

    def saved_job(self, root):
        model = root / "model"
        model.mkdir()
        (model / "weights").write_bytes(b"checked weights")
        executor = manifest(["not-executed"])
        job = {"job_id": "saved", "assignment_id": 23, "output_root": str(root),
               "training_config": {"executor_manifest": executor, "executor_operation": "prepare",
                                   "executor_parameters": {}, "executor_inputs": {}, "gpu_ids": ["0"]}}
        atomic_json(root / "executor-request.json", {"schema_version": 1, "job_id": "saved",
            "assignment_id": 23, "output_root": str(root), "operation": "prepare", "parameters": {},
            "inputs": {}, "resources": {"image": executor["image"], "gpu_ids": ["0"]}})
        atomic_json(root / "executor-result.json", {"schema_version": 1,
            "outputs": {"data": artifact("dataset", model)}})
        atomic_json(root / "reports/assignment-23.json", {"job_id": "saved", "assignment_id": 23,
            "status": "finalizing", "executor_exit_code": 0, "elapsed_seconds": 65, "gpu_count": 1})
        return job

    def test_gpu_export_exits_before_validation_then_cpu_checks_the_same_result(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            child = root / "export.py"
            child.write_text('''from pathlib import Path
from executor_sdk import request, result, artifact
r = request()
p = Path(r["output_root"]) / "model"
p.mkdir()
(p / "weights").write_bytes(b"trained")
result({"data": artifact("dataset", p)})
''')
            executor = manifest([sys.executable, str(child)])
            executor["operations"][0]["resources"]["gpu"] = True
            job = {"job_id": "gpu", "assignment_id": 1, "output_root": str(root / "attempt"),
                   "training_config": {"executor_manifest": executor, "executor_operation": "prepare",
                                       "executor_parameters": {}, "gpu_ids": ["0"], "gpu_lease_id": "lease"}}
            progress = Progress(job)
            with patch.dict(sys.modules, {"torch": SimpleNamespace(cuda=SimpleNamespace(is_available=lambda: True))}), \
                 patch("executor_runtime.validate_result", side_effect=AssertionError("validation used the GPU window")):
                run(job, progress)
            pending = json.loads((progress.root / "training-report.json").read_text())
            self.assertEqual(pending["status"], "finalizing")
            self.assertNotIn("outputs", pending)
            checked = finalize(job)
            self.assertEqual(checked["status"], "completed")
            self.assertEqual(checked["elapsed_seconds"], pending["elapsed_seconds"])
            self.assertEqual(checked["gpu_count"], 1)
            self.assertEqual(checked["result_finalization"]["status"], "verified")
            repeated = finalize(job)
            self.assertEqual(repeated["elapsed_seconds"], checked["elapsed_seconds"])
            self.assertEqual(repeated["outputs"], checked["outputs"])

    def test_timed_export_recovery_preserves_cost_stop_reason_and_original_receipt(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); job = self.saved_job(root)
            receipt_path = root / "reports/assignment-23.json"
            receipt = json.loads(receipt_path.read_text()); receipt["status"] = "failed"
            receipt["error_message"] = "hard deadline"
            atomic_json(receipt_path, receipt)
            atomic_json(root / "control.json", {"action": "stop", "assignment_id": 23, "reason": "time_limit"})
            job["recover_exported_result"] = True
            checked = finalize(job)
            self.assertEqual(checked["status"], "stopped")
            self.assertEqual(checked["stop_reason"], "time_limit")
            self.assertEqual(checked["elapsed_seconds"], 65)
            self.assertNotIn("error_message", checked)
            self.assertEqual(json.loads(receipt_path.with_suffix('.before-finalization.json').read_text()), receipt)

    def test_wrong_work_changed_inputs_and_changed_output_are_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); job = self.saved_job(root)
            altered = copy.deepcopy(job); altered["assignment_id"] = 24
            with self.assertRaisesRegex(ValueError, "assigned work"): finalize(altered)
            altered = copy.deepcopy(job); altered["training_config"]["executor_parameters"] = {"other": 1}
            with self.assertRaisesRegex(ValueError, "assigned work"): finalize(altered)
            (root / "model/weights").write_bytes(b"tampered")
            with self.assertRaisesRegex(ValueError, "checksums changed"): finalize(job)

    def test_failure_without_matching_bounded_stop_is_not_accepted(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); job = self.saved_job(root)
            receipt_path = root / "reports/assignment-23.json"
            receipt = json.loads(receipt_path.read_text()); receipt["status"] = "failed"
            atomic_json(receipt_path, receipt)
            with self.assertRaisesRegex(ValueError, "only exported"): finalize(job)
            job["recover_exported_result"] = True
            for assignment, reason in [(24, "time_limit"), (23, "operator_stop")]:
                atomic_json(root / "control.json", {"action": "stop", "assignment_id": assignment, "reason": reason})
                with self.assertRaises(ValueError): finalize(job)


if __name__ == "__main__":
    unittest.main()

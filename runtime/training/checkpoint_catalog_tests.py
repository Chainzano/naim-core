"""Check interrupted native saves without model computation or framework imports."""
import copy
import json
import os
from pathlib import Path
import tempfile
import unittest

from checkpoint_catalog import checked_catalog
from checkpoint_harvest import harvest
from executor_runtime import validate_result
from executor_runtime_tests import manifest
from training_checkpoint import FORMAT, TrainerCheckpoint
import training_checkpoint_tests as fixtures


class CheckpointCatalogTests(unittest.TestCase):
    def test_shared_weights_allow_link_changes_but_reject_changed_bytes(self):
        with tempfile.TemporaryDirectory() as temp:
            value, job, native = self.fixture(Path(temp).resolve())
            weights = native / "model.safetensors"
            alias = native.parent / "immutable.safetensors"
            os.link(weights, alias)
            TrainerCheckpoint(value, "fixture-trainer").mark(native)
            extra = native.parent / "another.safetensors"; os.link(weights, extra)
            self.assertEqual(checked_catalog(value)["step"], 3)
            alias.unlink(); extra.unlink()
            self.assertEqual(checked_catalog(value)["step"], 3)
            saved = weights.stat()
            weights.write_bytes(b"X" * saved.st_size)
            os.utime(weights, ns=(saved.st_atime_ns, saved.st_mtime_ns))
            with self.assertRaisesRegex(ValueError, "changed after"): checked_catalog(value)

    def fixture(self, root):
        value = fixtures.TrainingCheckpointTests().value(root)
        value.update(schema_version=1, job_id="failed-job", assignment_id=77)
        value["operation"] = "prepare"
        runtime = manifest(["python3", "-m", "fixture"])
        runtime["image"] = value["resources"]["image"]
        op = runtime["operations"][0]
        op["resources"]["gpu"] = True
        op["outputs"] = [
            {"key": "model", "type": "model", "label": "Model", "description": "Saved weights."},
            {"key": "checkpoint", "type": "checkpoint", "label": "Recovery", "description": "Complete native state.",
             "formats": [FORMAT], "required": False}]
        job = {"job_id": value["job_id"], "assignment_id": value["assignment_id"],
               "output_root": value["output_root"], "training_config": {
                   "executor_manifest": runtime, "executor_operation": value["operation"],
                   "executor_parameters": value["parameters"], "executor_inputs": value["inputs"],
                   "gpu_ids": value["resources"]["gpu_ids"]}}
        output = Path(value["output_root"])
        (output / "executor-request.json").write_text(json.dumps(value))
        native = output / "native/checkpoint-3"
        fixtures.native_files(native)
        recovery = TrainerCheckpoint(value, "fixture-trainer")
        recovery.mark(native)
        return value, job, native

    def test_completed_native_save_survives_process_failure(self):
        with tempfile.TemporaryDirectory() as temp:
            value, job, native = self.fixture(Path(temp).resolve())
            self.assertEqual(checked_catalog(value)["step"], 3)
            result = harvest(job)
            self.assertEqual(set(result["outputs"]), {"checkpoint"})
            self.assertEqual(result["checkpoint_recovery"]["status"], "verified")
            self.assertEqual(result["outputs"]["checkpoint"]["recovery_mode"], "full_state")
            self.assertTrue(Path(result["outputs"]["checkpoint"]["manifest_path"]).is_file())
            self.assertNotIn("status", result)  # Harvest does not change failed compute into success.
            self.assertEqual(checked_catalog(value)["step"], 3)
            operation = job["training_config"]["executor_manifest"]["operations"][0]
            with self.assertRaisesRegex(ValueError, "declared ports"):
                validate_result(copy.deepcopy(result), operation, value["output_root"], value["inputs"])

    def test_partial_overwrite_with_original_size_and_mtime_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            value, job, native = self.fixture(Path(temp).resolve())
            optimizer = native / "optimizer.pt"
            saved = optimizer.stat()
            optimizer.write_bytes(b"X" * saved.st_size)
            os.utime(optimizer, ns=(saved.st_atime_ns, saved.st_mtime_ns))
            with self.assertRaisesRegex(ValueError, "changed after"):
                harvest(job)
            self.assertFalse((Path(value["output_root"]) / "checkpoint-recovery.json").exists())

    def test_added_missing_and_linked_files_are_not_complete_state(self):
        for mutation in ["missing", "added", "symlink"]:
            with self.subTest(mutation=mutation), tempfile.TemporaryDirectory() as temp:
                value, job, native = self.fixture(Path(temp).resolve())
                if mutation == "missing": (native / "scheduler.pt").unlink()
                elif mutation == "added": (native / "partial.bin").write_bytes(b"incomplete")
                else: (native / "linked").symlink_to(native / "optimizer.pt")
                with self.assertRaises(ValueError): harvest(job)

    def test_original_assignment_context_and_saved_request_are_required(self):
        for field in ["assignment_id", "parameters", "image"]:
            with self.subTest(field=field), tempfile.TemporaryDirectory() as temp:
                value, job, native = self.fixture(Path(temp).resolve())
                if field == "assignment_id": job[field] += 1
                elif field == "parameters": job["training_config"]["executor_parameters"] = {"max_steps": 99}
                else: job["training_config"]["executor_manifest"]["image"] = "example.invalid/hf@sha256:" + "b" * 64
                with self.assertRaisesRegex(ValueError, "assigned work"):
                    harvest(job)

    def test_failed_result_cannot_register_model_or_weights_only(self):
        with tempfile.TemporaryDirectory() as temp:
            value, job, native = self.fixture(Path(temp).resolve())
            result = harvest(job)
            operation = job["training_config"]["executor_manifest"]["operations"][0]
            for invalid in [{"model": result["outputs"]["checkpoint"]},
                            {"checkpoint": {**result["outputs"]["checkpoint"], "recovery_mode": "weights_only"}}, {}]:
                with self.assertRaises(ValueError):
                    validate_result({"schema_version": 1, "outputs": invalid}, operation,
                                    value["output_root"], value["inputs"], checkpoint_only=True)


if __name__ == "__main__": unittest.main()

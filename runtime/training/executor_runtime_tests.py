"""Exercise executor isolation and result integrity without model execution."""
import copy
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from executor_runtime import run, validate_manifest, validate_result
from executor_sdk import artifact
from progress import Progress


def manifest(command):
    return {"schema_version": 1, "id": "test-files", "version": "1", "label": "File preparation",
            "description": "A file-only executor used for protocol checks.",
            "image": "example.invalid/training@sha256:" + "a" * 64,
            "operations": [{"id": "prepare", "label": "Prepare", "description": "Prepare a file artifact.",
                            "entrypoint": command, "inputs": [],
                            "outputs": [{"key": "data", "type": "dataset", "label": "Dataset", "description": "Prepared files."}],
                            "parameters": {"type": "object", "properties": {}, "additionalProperties": False},
                            "resources": {"gpu": False, "min_gpu_memory_mb": 0, "min_host_memory_mb": 1, "min_disk_mb": 1}}]}


class ExecutorRuntimeTests(unittest.TestCase):
    def test_format_columns_splits_and_manifest_metadata_are_enforced(self):
        from executor_sdk import artifact_manifest
        from artifact_contract import validate_port
        port = {"key": "data", "type": "dataset", "formats": ["naim-records-v1"],
                "columns": ["audio", "text"], "splits": ["train", "test"]}
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "records").mkdir()
            (root / "records/train.jsonl").write_text('{}\n')
            descriptor = artifact("dataset", root / "records", format="naim-records-v1",
                                  columns=["audio", "text"], splits={"train": 1, "test": 1})
            operation = {"outputs": [port]}
            checked = validate_result({"schema_version": 1, "outputs": {"data": descriptor}}, operation, root, {})["outputs"]["data"]
            restored = artifact_manifest(checked)
            self.assertEqual(restored["columns"], ["audio", "text"])
            tampered = {**checked, "format": "unchecked"}
            with self.assertRaisesRegex(ValueError, "descriptor differs"):
                artifact_manifest(tampered)
            for change in [{"format": "raw"}, {"columns": ["text"]}, {"splits": {"train": 1, "test": 0}}]:
                with self.assertRaises(ValueError):
                    validate_port({**checked, **change}, port)

    def test_schema_rejects_mutable_image_and_duplicate_operations(self):
        value = manifest([sys.executable, "prepare.py"])
        validate_manifest(value)
        bad = copy.deepcopy(value)
        bad["image"] = "example.invalid/training:latest"
        with self.assertRaises(Exception):
            validate_manifest(bad)
        value["operations"].append(copy.deepcopy(value["operations"][0]))
        with self.assertRaises(ValueError):
            validate_manifest(value)

    def test_file_integrity_and_output_kind_are_checked(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            data = root / "data"
            data.mkdir()
            (data / "rows.jsonl").write_text('{}\n')
            output = artifact("dataset", data)
            operation = manifest(["prepare"])["operations"][0]
            value = {"schema_version": 1, "outputs": {"data": output}}
            validate_result(copy.deepcopy(value), operation, root, {})
            (data / "rows.jsonl").write_text('{"changed":true}\n')
            with self.assertRaisesRegex(ValueError, "checksums changed"):
                validate_result(value, operation, root, {})
            output["kind"] = "model"
            with self.assertRaisesRegex(ValueError, "incompatible"):
                validate_result(value, operation, root, {})

    def test_result_cannot_reference_another_directory(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "other").mkdir()
            (root / "other" / "weights").write_bytes(b"outside")
            (root / "attempt").mkdir()
            value = {"schema_version": 1, "outputs": {"data": artifact("dataset", root / "other")}}
            with self.assertRaisesRegex(ValueError, "assignment directory"):
                validate_result(value, manifest(["prepare"])["operations"][0], root / "attempt", {})

    def test_real_subprocess_reports_verified_files_and_cannot_run_twice(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            child = root / "prepare.py"
            child.write_text('''from pathlib import Path
from executor_sdk import request, result, artifact, emit
value = request()
root = Path(value["output_root"]) / "prepared"
root.mkdir()
(root / "train.jsonl").write_text('{"text":"example"}\\n')
emit("metrics", prepared_rows=1)
result({"data": artifact("dataset", root)})
''')
            executor = manifest([sys.executable, str(child)])
            job = {"job_id": "files", "assignment_id": 1, "output_root": str(root / "attempt"),
                   "training_config": {"executor_manifest": executor, "executor_operation": "prepare",
                                       "executor_parameters": {}, "executor_inputs": {}, "gpu_ids": []}}
            progress = Progress(job)
            with patch.dict(os.environ, {"PYTHONPATH": str(Path(__file__).parent.resolve())}):
                run(job, progress)
            report = json.loads((progress.root / "training-report.json").read_text())
            self.assertEqual(report["status"], "completed")
            self.assertEqual(report["gpu_count"], 0)
            self.assertEqual(report["outputs"]["data"]["kind"], "dataset")
            self.assertEqual(report["executor_image"], executor["image"])
            self.assertTrue(report["outputs"]["data"]["sha256"])
            with self.assertRaisesRegex(ValueError, "already exists"):
                run(job, progress)

    def test_nonzero_exit_is_not_accepted(self):
        with tempfile.TemporaryDirectory() as temp:
            job = {"job_id": "fails", "assignment_id": 1, "output_root": temp,
                   "training_config": {"executor_manifest": manifest([sys.executable, "-c", "raise SystemExit(7)"]),
                                       "executor_operation": "prepare", "executor_parameters": {}, "gpu_ids": []}}
            with self.assertRaisesRegex(RuntimeError, "code 7"):
                run(job, Progress(job))
            self.assertFalse((Path(temp) / "training-report.json").exists())

    def test_generated_cpp_schema_matches_source(self):
        root = Path(__file__).resolve().parents[2]
        source = (root / "runtime/training/contracts/executor.schema.json").read_text()
        include = root / "controller/src/training/training_executor_schema.inc"
        if not include.is_file():
            self.skipTest("source include is checked by the repository gate")
        generated = include.read_text()
        self.assertEqual(generated, 'R"SCHEMA(' + source + ')SCHEMA"\n')


if __name__ == "__main__":
    unittest.main()

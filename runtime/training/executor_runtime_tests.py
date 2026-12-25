"""Exercise executor isolation and result integrity without model execution."""
import copy
import json
import os
from pathlib import Path
import sys
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from executor_runtime import finalization_deadline, run, validate_manifest, validate_result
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
    def test_group_publishes_finalizing_only_after_all_local_workers_report(self):
        from group_launcher import launch
        from progress import worker_report_path

        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            executor = manifest([sys.executable, "-m", "executors.speech"])
            executor["operations"][0].update(category="train")
            executor["operations"][0]["resources"].update(gpu=True, training_group=True)
            devices = ["2", "5"]
            job = {
                "job_id": "group", "assignment_id": 1, "node_name": "first",
                "output_root": str(root), "runner_profile": "naim-executor",
                "training_group": {"id": "group:1", "mode": "independent", "world_size": 2,
                                   "node_index": 0, "rank_offset": 0,
                                   "workers": [{"node_name": "first", "gpu_ids": devices}]},
                "training_config": {"executor_manifest": executor, "executor_operation": "prepare",
                                    "executor_parameters": {}, "gpu_ids": devices},
            }

            def worker(command, env):
                rank = int(env["NAIM_GROUP_RANK"])
                item = json.loads(Path(command[-1]).read_text())
                Progress(item, group_worker=True).report("completed" if rank else "finalizing")
                self.assertFalse((root / "training-report.json").exists())
                return SimpleNamespace(poll=lambda: 0, wait=lambda _timeout: 0, returncode=0)

            with patch("group_launcher.subprocess.Popen", side_effect=worker):
                launch(job, Progress(job))
            report = json.loads((root / "training-report.json").read_text())
            self.assertEqual(report["status"], "finalizing")
            self.assertEqual(report["gpu_count"], 2)
            self.assertEqual([item["status"] for item in report["training_workers"]],
                             ["finalizing", "completed"])
            for index in range(2):
                worker_root = root if index == 0 else root / "workers" / str(index)
                self.assertTrue(worker_report_path(worker_root, 1).is_file())

    def test_joint_fp16_skips_the_same_update_on_every_rank(self):
        try:
            import torch
        except ImportError:
            self.skipTest("requires torch")
        from group_entry import GroupGradScaler

        for local_overflow in (False, True):
            with self.subTest(local_overflow=local_overflow):
                weight = torch.nn.Parameter(torch.tensor([1.0]))
                optimizer = torch.optim.AdamW([weight], lr=.1, weight_decay=0)
                scaler = GroupGradScaler("cpu", init_scale=8.0)
                channel = SimpleNamespace(reduce=lambda label, value, combine: combine([value, bytes([1])]))
                with patch("group_entry.current", return_value=SimpleNamespace(channel=channel)):
                    multiplier = float("inf") if local_overflow else 1.0
                    scaler.scale((weight * multiplier).sum()).backward()
                    scaler.unscale_(optimizer)
                    scaler.step(optimizer)
                    scaler.update()
                torch.testing.assert_close(weight.detach(), torch.tensor([1.0]))
                self.assertEqual(scaler.get_scale(), 4.0)
                self.assertFalse(optimizer.state)

                optimizer.zero_grad()
                channel.reduce = lambda label, value, combine: combine([value, bytes([0])])
                with patch("group_entry.current", return_value=SimpleNamespace(channel=channel)):
                    scaler.scale(weight.sum()).backward()
                    scaler.step(optimizer)
                    scaler.update()
                torch.testing.assert_close(weight.detach(), torch.tensor([.9]))
                self.assertEqual(scaler.get_scale(), 4.0)

    def test_completion_work_has_no_clock_limit_but_obeys_stop_and_gpu_budget(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            progress = Progress({"job_id": "check", "assignment_id": 1,
                "output_root": str(root), "training_config": {"completion_policy": "until_result"}})
            progress.started -= 48 * 3600
            self.assertFalse(progress.should_stop())
            (root / "control.json").write_text(json.dumps({"assignment_id": 1, "action": "stop", "reason": "gpu_budget"}))
            self.assertTrue(progress.should_stop())
            self.assertEqual(progress.stop_reason, "gpu_budget")
            (root / "control.json").unlink()
            progress.config.update(max_runtime_seconds=60, workflow_limit_reason="time_limit")
            progress.stop_reason = ""
            self.assertTrue(progress.should_stop())
            self.assertEqual(progress.stop_reason, "time_limit")

    def test_finalization_uses_the_earliest_limit_and_declared_checkpoint_output(self):
        operation = manifest(["prepare"])["operations"][0]
        job = {"training_config": {"max_runtime_seconds": 120},
               "gpu_lease_deadline_monotonic_ms": 80000}
        self.assertIsNone(finalization_deadline(job, operation, 0))
        operation["resources"]["gpu"] = True
        self.assertEqual(finalization_deadline(job, operation, 0), 50)
        operation["outputs"].append({"key": "state", "type": "checkpoint"})
        self.assertEqual(finalization_deadline(job, operation, 0), 40)
        job["gpu_lease_deadline_monotonic_ms"] = 200000
        self.assertEqual(finalization_deadline(job, operation, 0), 60)
        job["training_config"]["max_runtime_seconds"] = 3600
        job["gpu_lease_deadline_monotonic_ms"] = 3000000
        self.assertEqual(finalization_deadline(job, operation, 0), 2880)

    def test_native_save_finishes_inside_the_original_lease(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            child = root / "save.py"
            child.write_text('''from pathlib import Path
import time
from executor_sdk import request, result, artifact, stopped
value = request()
while not stopped(): time.sleep(.01)
time.sleep(.6)
target = Path(value["output_root"]) / "saved"
target.mkdir()
(target / "records.jsonl").write_text('{}\\n')
result({"data": artifact("dataset", target)})
''')
            executor = manifest([sys.executable, str(child)])
            operation = executor["operations"][0]
            operation["resources"]["gpu"] = True
            operation["outputs"].append({"key": "state", "type": "checkpoint",
                "label": "Native state", "description": "Saved native state.", "required": False})
            job = {"job_id": "native-save", "assignment_id": 1, "output_root": str(root / "attempt"),
                   "training_config": {"executor_manifest": executor, "executor_operation": "prepare",
                       "executor_parameters": {}, "gpu_ids": ["0"], "max_runtime_seconds": 8,
                       "workflow_limit_reason": "gpu_budget"}}
            progress = Progress(job)
            job["gpu_lease_deadline_monotonic_ms"] = int((progress.started + 8) * 1000)
            original_deadline = job["gpu_lease_deadline_monotonic_ms"]
            cuda_probe = SimpleNamespace(cuda=SimpleNamespace(is_available=lambda: True))
            # Only CUDA admission is mocked. The child performs file I/O, no model work.
            with patch.dict(sys.modules, {"torch": cuda_probe}):
                run(job, progress)
            report = json.loads((progress.root / "training-report.json").read_text())
            self.assertEqual(report["status"], "stopped")
            self.assertEqual(report["stop_reason"], "gpu_budget")
            self.assertTrue(report["outputs"]["data"]["sha256"])
            self.assertEqual(job["gpu_lease_deadline_monotonic_ms"], original_deadline)
            self.assertLess(time.monotonic(), original_deadline / 1000)

    def test_stop_before_export_is_failed_without_publishable_outputs(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            child = root / "interrupted.py"
            child.write_text('''import signal, time
from pathlib import Path
from executor_sdk import request
value = request()
signal.signal(signal.SIGTERM, lambda *args: exit(0))
Path(value["output_root"], "ready").touch()
while True: time.sleep(.01)
''')
            job = {"job_id": "interrupted", "assignment_id": 1, "output_root": str(root / "attempt"),
                   "training_config": {"executor_manifest": manifest([sys.executable, str(child)]),
                       "executor_operation": "prepare", "executor_parameters": {}, "gpu_ids": []}}
            class StopWhenReady(Progress):
                def should_stop(self):
                    if (self.root / "ready").exists():
                        self.stop_reason = "time_limit"
                        return True
                    return False
            progress = StopWhenReady(job)
            run(job, progress)
            report = json.loads((progress.root / "training-report.json").read_text())
            self.assertEqual(report["status"], "failed")
            self.assertEqual(report["stop_reason"], "time_limit")
            self.assertIn("Recover a verified native checkpoint", report["error_message"])
            self.assertNotIn("outputs", report)

    def test_framework_stop_keeps_the_bound_gpu_deadline_reason(self):
        from executors.framework_support import FrameworkProgress
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            value = {"job_id": "job", "assignment_id": 12, "output_root": str(root)}
            (root / "control.json").write_text(json.dumps({"action": "stop", "assignment_id": 12,
                "reason": "gpu_lease_deadline"}))
            progress = FrameworkProgress(value)
            self.assertTrue(progress.should_stop())
            self.assertEqual(progress.stop_reason, "gpu_budget")
            (root / "control.json").write_text(json.dumps({"action": "stop", "assignment_id": 13,
                "reason": "gpu_lease_deadline"}))
            with patch("executors.framework_support.stopped", return_value=False):
                other = FrameworkProgress(value)
                self.assertFalse(other.should_stop())

    def test_supervisor_artifact_measurement_reports_without_child_environment(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            target = root / "payload"; target.mkdir()
            (target / "data").write_bytes(b"checked content")
            progress = Progress({"job_id": "parent", "assignment_id": 3, "output_root": str(root)})
            with patch.dict(os.environ, {}, clear=True):
                measured = artifact("dataset", target, progress=progress)
            rows = [json.loads(line) for line in (root / "metrics.jsonl").read_text().splitlines()]
            self.assertEqual(rows[0]["phase"], "hashing-artifact")
            self.assertEqual(rows[0]["checked_bytes"], len(b"checked content"))
            self.assertEqual(rows[0]["total_files"], 1)
            self.assertEqual(rows[0]["job_id"], "parent")
            self.assertEqual(rows[0]["attempt"], 3)
            (target / "data").write_bytes(b"changed content")
            with self.assertRaisesRegex(ValueError, "checksums changed"):
                validate_result({"schema_version": 1, "outputs": {"data": measured}},
                                manifest(["prepare"])["operations"][0], root, {}, progress=progress)

    def test_artifact_lists_validate_each_type_and_keep_scalar_ports_strict(self):
        from artifact_contract import validate_port
        port = {"key": "sources", "type": "dataset", "multiple": True}
        values = [{"kind": "dataset"}, {"kind": "dataset"}]
        self.assertEqual(validate_port(values, port), values)
        for invalid in [{"kind": "dataset"}, [], values + [{"kind": "model"}], values * 129]:
            with self.assertRaises(ValueError): validate_port(invalid, port)
        with self.assertRaises(ValueError): validate_port(values, {**port, "multiple": False})

    def test_shared_verification_does_not_skip_invalid_dependency_edges(self):
        from artifact_transfer import verify
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root / "payload").write_bytes(b"payload")
            value = artifact("dataset", root)
            checked = set()
            with patch("input_verification.verify_files", wraps=__import__("input_verification").verify_files) as files:
                verify(value, checked=checked)
                verify(value, checked=checked)
                self.assertEqual(files.call_count, 1)
                bad = {**value, "dependency_bindings": {"unexpected": value}}
                with self.assertRaisesRegex(ValueError, "every artifact dependency"):
                    verify(bad, checked=checked)

    def test_identical_files_on_distinct_ports_keep_distinct_checked_manifests(self):
        from executor_sdk import artifact_manifest
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            outputs = {}
            for key in ["candidate", "reference"]:
                target = root / key; target.mkdir()
                (target / "weights").write_bytes(b"same-weights")
                outputs[key] = artifact("model", target, format="test-model", label=key)
            ports = [{"key": key, "type": "model"} for key in outputs]
            checked = validate_result({"schema_version": 1, "outputs": outputs}, {"outputs": ports}, root, {})["outputs"]
            self.assertEqual(checked["candidate"]["sha256"], checked["reference"]["sha256"])
            self.assertNotEqual(checked["candidate"]["manifest_path"], checked["reference"]["manifest_path"])
            for key in outputs:
                self.assertEqual(Path(artifact_manifest(checked[key])["path"]), (root / key).resolve())

    def test_console_progress_keeps_split_utf8_and_final_partial_line(self):
        from executor_runtime import ConsoleProgress
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); console = root / "console"
            console.write_bytes(b"")
            progress = Progress({"job_id": "console", "output_root": str(root), "assignment_id": 1})
            reader = ConsoleProgress(console, progress)
            payload = "Loading 🙂 model\n".encode()
            with console.open("ab") as stream:
                stream.write(payload[:10]); stream.flush()
                reader.poll()
                stream.write(payload[10:] + b"Last line"); stream.flush()
                reader.poll()
            reader.poll(final=True)
            messages = [json.loads(line)["message"] for line in (root / "logs.jsonl").read_text().splitlines()]
            self.assertEqual(messages, ["Loading 🙂 model", "Last line"])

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
            for key in ["format", "source_job_id"]:
                tampered = {**checked, key: "unchecked"}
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
import os
from executor_sdk import request, result, artifact, emit
value = request()
root = Path(value["output_root"]) / "prepared"
root.mkdir()
(root / "train.jsonl").write_text('{"text":"example"}\\n')
(root / "workspace.txt").write_text(os.environ["NAIM_EXECUTOR_WORKSPACE_BYTES"])
emit("metrics", prepared_rows=1)
result({"data": artifact("dataset", root)})
''')
            executor = manifest([sys.executable, str(child)])
            job = {"job_id": "files", "assignment_id": 1, "output_root": str(root / "attempt"),
                   "training_config": {"executor_manifest": executor, "executor_operation": "prepare",
                                       "executor_parameters": {}, "executor_inputs": {}, "gpu_ids": [], "min_free_disk_bytes": 65536,
                                       "previous_output_root": str(root / "previous-attempt"),
                                       "recovery_input": {"mode": "weights_only", "version": "a" * 64}}}
            progress = Progress(job)
            with patch.dict(os.environ, {"PYTHONPATH": str(Path(__file__).parent.resolve()), "NAIM_EXECUTOR_WORKSPACE_BYTES": "999999"}):
                run(job, progress)
            report = json.loads((progress.root / "training-report.json").read_text())
            self.assertEqual(report["status"], "completed")
            self.assertEqual(report["gpu_count"], 0)
            self.assertEqual(report["outputs"]["data"]["kind"], "dataset")
            metrics = [json.loads(line) for line in (progress.root / "metrics.jsonl").read_text().splitlines()]
            self.assertTrue(any(row.get("verification_file_bytes") for row in metrics))
            events = [json.loads(line) for line in (progress.root / "events.jsonl").read_text().splitlines()]
            self.assertTrue(any(row.get("phase") == "finalizing" for row in events))
            self.assertEqual(report["executor_image"], executor["image"])
            request = json.loads((progress.root / "executor-request.json").read_text())
            self.assertEqual(request["recovery_input"], job["training_config"]["recovery_input"])
            self.assertEqual(request["previous_output_root"], job["training_config"]["previous_output_root"])
            self.assertTrue(report["outputs"]["data"]["sha256"])
            self.assertEqual((progress.root / "prepared/workspace.txt").read_text(), "65536")
            with self.assertRaisesRegex(ValueError, "already exists"):
                run(job, progress)

    def test_cooperative_save_can_finish_after_ten_seconds(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            child = root / "save.py"
            child.write_text('''from pathlib import Path
import signal, time
from executor_sdk import request, result, artifact
value = request()
root = Path(value["output_root"])
def save(signum, frame):
    time.sleep(10.25)
    target = root / "saved"
    target.mkdir()
    (target / "records.jsonl").write_text('{}\\n')
    result({"data": artifact("dataset", target)})
    raise SystemExit(0)
signal.signal(signal.SIGTERM, save)
(root / "ready").touch()
while True: time.sleep(.1)
''')
            job = {"job_id": "save", "assignment_id": 1, "output_root": str(root / "attempt"),
                   "training_config": {"executor_manifest": manifest([sys.executable, str(child)]),
                       "executor_operation": "prepare", "executor_parameters": {}, "gpu_ids": []}}
            class StopWhenReady(Progress):
                def should_stop(self):
                    if (self.root / "ready").exists():
                        self.stop_reason = "operator_stop"
                        return True
                    return False
            progress = StopWhenReady(job)
            run(job, progress)
            report = json.loads((progress.root / "training-report.json").read_text())
            self.assertEqual(report["status"], "stopped")
            self.assertTrue(report["outputs"]["data"]["sha256"])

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
        include = root / "control/src/training/training_executor_schema.inc"
        if not include.is_file():
            self.skipTest("source include is checked by the repository gate")
        generated = include.read_text()
        self.assertEqual(generated, 'R"SCHEMA(' + source + ')SCHEMA"\n')


if __name__ == "__main__":
    unittest.main()

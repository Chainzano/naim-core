"""Check shared CPU preparation, owned replicas and later input integrity."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from artifact_contract import manifest_document
from artifact_transfer import verify
from executor_runtime import validate_manifest, validate_result
from executor_sdk import artifact, checksum
from executors.core import verify_inputs
from executors.core_manifest import build


class SharedInputPreparationTests(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name).resolve()
        self.output = self.root / "run/prepare"
        self.output.mkdir(parents=True)
        self.environment = {"NAIM_TRAINING_VERIFICATION_ROOT": str(self.root / "run/verification-cache"),
                            "NAIM_EXECUTOR_OUTPUT": str(self.output),
                            "NAIM_EXECUTOR_ASSIGNMENT": "1", "NAIM_TRAINING_JOB_ID": "prepare"}
        self.operation = next(item for item in validate_manifest(build("fixture/files@sha256:" + "0" * 64))["operations"]
                              if item["id"] == "verify_inputs")

    def source(self, name, kind="dataset", dependencies=None):
        path = self.output / "inputs" / name
        path.mkdir(parents=True)
        (path / "payload").write_bytes(name.encode())
        value = artifact(kind, path, format="fixture", dependencies=dependencies or [])
        manifest = self.output / "manifests" / (name + ".json")
        manifest.parent.mkdir(exist_ok=True)
        manifest.write_text(json.dumps(manifest_document(value)))
        value.update(manifest_path=str(manifest), manifest_sha256=checksum(manifest))
        return value

    def request(self, sources, output=None):
        return {"job_id": "prepare", "assignment_id": 1,
                "output_root": str(output or self.output), "inputs": {"artifacts": sources}}

    def test_shared_inputs_are_verified_before_consumer_and_owned_copies_are_recorded(self):
        model = self.source("model", "model")
        data = self.source("data")
        cache = self.source("cache", "cache", [{"key": "source", **{
            name: data[name] for name in ["kind", "format", "sha256"]}}])
        cache["dependency_bindings"] = {"source": data}
        sources, opened = [model, data, cache], []
        original_open = Path.open

        def traced(path, mode="r", *args, **kwargs):
            if path.name == "payload" and mode == "rb":
                opened.append(path)
            return original_open(path, mode, *args, **kwargs)

        with patch.dict(os.environ, self.environment), patch.object(Path, "open", traced), \
                patch("executors.core.result") as result:
            verify_inputs(self.request(sources))
            self.assertEqual(len(opened), 3)
            outputs = result.call_args.args[0]
            self.assertTrue(outputs["report"]["complete"])
            self.assertEqual(set(outputs["report"]["artifact_ids"]), {item["sha256"] for item in sources})
            checked = validate_result({"schema_version": 1, "outputs": outputs}, self.operation,
                                      self.output, {"artifacts": sources})
            self.assertEqual({item["sha256"] for item in checked["materialized_replicas"]},
                             {item["sha256"] for item in sources})
            opened.clear()
            # Another action in this run checks the same local versions.
            for source in sources:
                verify(source)
            self.assertEqual(opened, [])
        self.assertFalse(self.operation["resources"]["gpu"])
        self.assertTrue(self.operation["owned_input_views"])

    def test_same_size_mutation_cannot_use_a_shared_receipt(self):
        source = self.source("data")
        with patch.dict(os.environ, self.environment), patch("executors.core.result") as result:
            verify_inputs(self.request([source]))
            result.reset_mock()
            payload = Path(source["path"]) / "payload"
            before = payload.stat()
            payload.write_bytes(b"evil")
            os.utime(payload, ns=(before.st_atime_ns, before.st_mtime_ns))
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                verify_inputs(self.request([source], self.root / "run/another-action"))
            result.assert_not_called()

    def test_missing_dependency_fails_before_a_preparation_report(self):
        source = self.source("data")
        cache = self.source("cache", "cache", [{"key": "source", **{
            name: source[name] for name in ["kind", "format", "sha256"]}}])
        with patch.dict(os.environ, self.environment), patch("executors.core.result") as result:
            with self.assertRaisesRegex(ValueError, "prepare every"):
                verify_inputs(self.request([cache]))
            result.assert_not_called()

    def test_empty_inputs_cannot_report_success(self):
        with patch("executors.core.result") as result:
            with self.assertRaisesRegex(ValueError, "at least one"):
                verify_inputs(self.request([]))
            result.assert_not_called()


if __name__ == "__main__":
    unittest.main()

"""Check dependency identity, immutable metadata and checked location bindings."""
import copy
import errno
import os
from pathlib import Path
import shutil
import tempfile
import unittest
from unittest.mock import patch

from artifact_identity import identity
from artifact_transfer import materialize, verify
from executor_sdk import artifact, artifact_manifest, checksum
from executor_runtime import validate_result


class ArtifactIdentityTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(); self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name).resolve()
        environment = patch.dict(os.environ, {"NAIM_TRAINING_VERIFICATION_ROOT": str(self.root / "receipts")})
        environment.start(); self.addCleanup(environment.stop)

    def make(self, name, payload=b"checked", **metadata):
        root = self.root / name; root.mkdir()
        (root / "data").write_bytes(payload)
        return artifact("dataset", root, format="fixture-records", **metadata)

    def reference(self, value, key="source"):
        return {"key": key, **{name: value[name] for name in ["kind", "format", "sha256"]}}

    def test_identity_survives_relocation_but_binds_type_format_and_dependencies(self):
        child = self.make("child")
        descriptor = self.make("source", dependencies=[self.reference(child)])
        shutil.copytree(descriptor["path"], self.root / "other")
        moved = artifact("dataset", self.root / "other", format="fixture-records", dependencies=descriptor["dependencies"])
        self.assertEqual(moved["sha256"], descriptor["sha256"])
        self.assertNotEqual(descriptor["sha256"], self.make("leaf")["sha256"])
        self.assertNotEqual(descriptor["sha256"], artifact("model", descriptor["path"], format="fixture-records", dependencies=descriptor["dependencies"])["sha256"])
        self.assertNotEqual(descriptor["sha256"], artifact("dataset", descriptor["path"], format="other-format", dependencies=descriptor["dependencies"])["sha256"])

    def test_materialized_graph_context_is_not_immutable_manifest_metadata(self):
        import json
        source = self.make("saved")
        selected = {**source, "workflow_run_id": "new-run",
                    "workflow_stage_id": "saved-input", "workflow_output_key": "output",
                    "workflow_result_id": source["sha256"]}
        target = self.root / "new-run"
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(target),
                "NAIM_TRAINING_JOB_ID": "copy", "NAIM_EXECUTOR_ASSIGNMENT": "1"}):
            moved = materialize(selected, target / "materialized")
            checked = validate_result({"schema_version": 1, "outputs": {"data": moved}},
                {"outputs": [{"key": "data", "type": "dataset"}]}, target,
                {"artifact": selected})["outputs"]["data"]
        self.assertEqual(checked["sha256"], source["sha256"])
        self.assertEqual(checked["workflow_stage_id"], "saved-input")
        document = json.loads(Path(checked["manifest_path"]).read_text())
        for key in ["workflow_run_id", "workflow_stage_id", "workflow_output_key", "workflow_result_id"]:
            self.assertNotIn(key, document)
        verify(checked)

    def test_cross_mount_materialization_cannot_silently_copy_payloads(self):
        source = self.make("shared-source")
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(self.root / "attempt")}), \
                patch("artifact_transfer.os.link", side_effect=OSError(errno.EXDEV, "different mount")), \
                patch("artifact_transfer.shutil.copyfile") as copy_file:
            with self.assertRaisesRegex(ValueError, "checked input views"):
                materialize(source, self.root / "attempt/materialized")
            copy_file.assert_not_called()
        self.assertEqual(list((self.root / "attempt/materialized").iterdir()), [])

    def test_owned_checked_view_is_returned_without_a_second_payload(self):
        target = self.root / "owned-attempt"
        target.mkdir()
        source = self.make("owned-attempt/input")
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(target)}), \
                patch("artifact_transfer.os.link", side_effect=OSError(errno.EXDEV, "different mount")):
            output = materialize(source, target / "materialized")
            checked = validate_result({"schema_version": 1, "outputs": {"output": output}},
                {"outputs": [{"key": "output", "type": "dataset"}]}, target, {"artifact": source})
        self.assertEqual(checked["outputs"]["output"]["sha256"], source["sha256"])
        self.assertEqual(Path(output["path"]), Path(source["path"]))
        self.assertFalse((target / "materialized").exists())

    def test_dependency_order_is_canonical_and_duplicate_keys_are_rejected(self):
        a, b = self.make("a", b"a"), self.make("b", b"b")
        refs = [self.reference(a, "a"), self.reference(b, "b")]
        one = self.make("one", dependencies=refs)
        two = self.make("two", dependencies=list(reversed(refs)))
        self.assertEqual(one["sha256"], two["sha256"])
        with self.assertRaisesRegex(ValueError, "distinct"):
            self.make("duplicate", dependencies=[refs[0], refs[0]])

    def test_missing_wrong_or_changed_dependency_fails_verification(self):
        child = self.make("child")
        parent = self.make("parent", dependencies=[self.reference(child)])
        with self.assertRaisesRegex(ValueError, "prepare every"): verify(parent)
        parent["dependency_bindings"] = {"source": child}
        verify(parent)
        wrong = self.make("wrong", b"other!!")
        with self.assertRaisesRegex(ValueError, "binding differs"):
            verify({**parent, "dependency_bindings": {"source": wrong}})
        (Path(child["path"]) / "data").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "checksum mismatch"): verify(parent)

    def test_shared_dependency_is_checked_once_and_later_calls_detect_changes(self):
        from input_verification import verify_files
        child = self.make("shared")
        parents = [self.make(name, dependencies=[self.reference(child)]) for name in ["left", "right"]]
        for parent in parents:
            parent["dependency_bindings"] = {"source": child}
        root = self.make("root", dependencies=[self.reference(parent, str(n)) for n, parent in enumerate(parents)])
        root["dependency_bindings"] = {str(n): parent for n, parent in enumerate(parents)}
        with patch("input_verification.verify_files", wraps=verify_files) as measured:
            verify(root)
        self.assertEqual(measured.call_count, 4)
        (Path(child["path"]) / "data").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            verify(root)

    def test_materialization_checks_each_owned_payload_once_and_rechecks_later_changes(self):
        from input_verification import verify_files
        target = self.root / "attempt"
        target.mkdir()
        child = self.make("attempt/child")
        parents = [self.make("attempt/" + name, name.encode(), dependencies=[self.reference(child)])
                   for name in ["left", "right"]]
        for parent in parents:
            parent["dependency_bindings"] = {"source": child}
        root = self.make("attempt/root", dependencies=[self.reference(parent, str(n)) for n, parent in enumerate(parents)])
        root["dependency_bindings"] = {str(n): parent for n, parent in enumerate(parents)}
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(target)}), \
                patch("input_verification.verify_files", wraps=verify_files) as measured:
            output = materialize(root, target / "materialized")
        self.assertEqual(measured.call_count, 4)
        self.assertEqual(output["sha256"], root["sha256"])
        self.assertEqual(output["dependency_bindings"]["0"]["dependency_bindings"]["source"]["sha256"], child["sha256"])
        (Path(child["path"]) / "data").write_bytes(b"changed")
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(target)}), \
                self.assertRaisesRegex(ValueError, "checksum mismatch"):
            materialize(root, target / "again")

    def test_materialization_reports_checks_without_one_event_per_small_file(self):
        import json
        from executors.framework_support import FrameworkProgress
        target = self.root / "attempt"
        source_root = target / "input"; source_root.mkdir(parents=True)
        for index in range(40):
            (source_root / str(index)).write_bytes(b"payload")
        source = artifact("dataset", source_root, format="fixture-records")
        value = {"job_id": "prepare", "assignment_id": 1, "output_root": str(target)}
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(target),
                "NAIM_TRAINING_JOB_ID": "prepare", "NAIM_EXECUTOR_ASSIGNMENT": "1"}):
            materialize(source, target / "materialized", FrameworkProgress(value))
        rows = [json.loads(line) for line in (target / "metrics.jsonl").read_text().splitlines()]
        self.assertTrue(any(row.get("verification_file_bytes") for row in rows))
        self.assertTrue(any(row.get("phase") == "verified-inputs" and row.get("checked_files") == 40 for row in rows))
        events = target / "events.jsonl"
        self.assertFalse(events.exists(), "Small input files must not each write a progress event.")

    def test_repeated_payload_still_checks_each_binding_and_each_location(self):
        child = self.make("shared")
        parent = self.make("parent", dependencies=[self.reference(child)])
        parent["dependency_bindings"] = {"source": child}
        other = copy.deepcopy(parent)
        other["dependency_bindings"] = {"source": self.make("wrong", b"another")}
        root = self.make("root", dependencies=[self.reference(parent, "a"), self.reference(parent, "b")])
        root["dependency_bindings"] = {"a": parent, "b": other}
        with self.assertRaisesRegex(ValueError, "binding differs"):
            verify(root)
        relocated = self.make("relocated")
        self.assertEqual(child["sha256"], relocated["sha256"])
        root = self.make("locations", dependencies=[self.reference(child, "a"), self.reference(relocated, "b")])
        root["dependency_bindings"] = {"a": child, "b": relocated}
        (Path(relocated["path"]) / "data").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            verify(root)

    def test_dependency_depth_remains_bounded(self):
        value = self.make("leaf")
        for number in range(32):
            parent = self.make(str(number), dependencies=[self.reference(value)])
            parent["dependency_bindings"] = {"source": value}
            value = parent
        with self.assertRaisesRegex(ValueError, "32 levels"):
            verify(value)

    def test_compact_manifest_protects_dependency_references(self):
        child = self.make("child")
        operation = self.root / "operation"; operation.mkdir()
        parent_root = operation / "parent"; parent_root.mkdir(); (parent_root / "data").write_bytes(b"view")
        parent = artifact("dataset", parent_root, format="fixture-records", dependencies=[self.reference(child)])
        checked = validate_result({"schema_version": 1, "outputs": {"data": parent}},
            {"outputs": [{"key": "data", "type": "dataset"}]}, operation, {"source": child})["outputs"]["data"]
        self.assertEqual(artifact_manifest(checked)["dependencies"], parent["dependencies"])
        changed = copy.deepcopy(checked); changed["dependencies"][0]["sha256"] = "a" * 64
        with self.assertRaisesRegex(ValueError, "checked manifest: dependencies"): artifact_manifest(changed)

    def test_output_cannot_register_an_unconnected_dependency_or_outside_root(self):
        child = self.make("child")
        operation = self.root / "operation"; operation.mkdir()
        parent_root = operation / "parent"; parent_root.mkdir(); (parent_root / "data").write_bytes(b"view")
        parent = artifact("dataset", parent_root, format="fixture-records", dependencies=[self.reference(child)])
        ports = {"outputs": [{"key": "data", "type": "dataset"}]}
        with self.assertRaisesRegex(ValueError, "checked input or declared output"):
            validate_result({"schema_version": 1, "outputs": {"data": parent}}, ports, operation, {})
        with self.assertRaisesRegex(ValueError, "inside its assignment"):
            validate_result({"schema_version": 1, "outputs": {"data": child}}, ports, operation, {})

    def test_ambiguous_file_paths_and_old_contracts_need_explicit_import(self):
        value = self.make("files")
        for name in ["../outside", "/absolute", "C:/escape", "a//b", "a\\b", "."]:
            with self.subTest(name=name), self.assertRaises(ValueError):
                identity("dataset", "records", [{**value["files"][0], "path": name}], [])
        with self.assertRaisesRegex(ValueError, "contract v2"):
            verify({key: item for key, item in value.items() if key != "artifact_contract_version"})

    def test_dependency_transfer_restores_a_dag_without_old_worker_paths(self):
        import tarfile
        source = self.root / "producer"; source.mkdir()
        leaf_path = source / "leaf"; leaf_path.mkdir(); (leaf_path / "data").write_bytes(b"audio")
        leaf = artifact("dataset", leaf_path, format="fixture-records")
        cache_path = source / "cache"; cache_path.mkdir(); (cache_path / "data").write_bytes(b"features")
        cache = artifact("cache", cache_path, format="fixture-features", dependencies=[self.reference(leaf)])
        view_path = source / "view"; view_path.mkdir(); (view_path / "data").write_bytes(b"view")
        view = artifact("dataset", view_path, format="fixture-view",
                        dependencies=[self.reference(leaf, "audio"), self.reference(cache, "features")])
        checked = validate_result({"schema_version":1, "outputs":{"leaf":leaf, "cache":cache, "view":view}},
            {"outputs":[{"key":key,"type":value["kind"]} for key,value in {"leaf":leaf,"cache":cache,"view":view}.items()]},
            source, {})["outputs"]
        archive = self.root / "producer.tar"
        with tarfile.open(archive, "w") as writer:
            for path in source.iterdir(): writer.add(path, arcname=path.name)
        archive_sha = checksum(archive)
        versions = {value["sha256"]:value for value in checked.values()}
        def transfer(value):
            return {**value, "node_name":"store01", "artifact_relative_path":Path(value["path"]).relative_to(source).as_posix(),
                "transfer":{"archive_path":str(archive), "archive_sha256":archive_sha},
                "dependency_bindings":{ref["key"]:transfer(versions[ref["sha256"]]) for ref in value["dependencies"]}}
        remote = transfer(checked["view"])
        shutil.rmtree(source)
        attempt = self.root / "destination"
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT":str(attempt), "NAIM_TRAINING_JOB_ID":"copy", "NAIM_EXECUTOR_ASSIGNMENT":"2", "NAIM_EXECUTOR_NODE":"buildhost"}):
            moved = materialize(remote, attempt / "materialized")
            self.assertEqual(moved["sha256"], view["sha256"])
            direct = moved["dependency_bindings"]["audio"]
            nested = moved["dependency_bindings"]["features"]["dependency_bindings"]["source"]
            self.assertEqual(direct["path"], nested["path"], "a shared dependency was copied twice")
            result = validate_result({"schema_version":1, "outputs":{"data":moved},
                "materialized_replicas":[{"path":"/private/untrusted"}]},
                {"outputs":[{"key":"data","type":"dataset"}]}, attempt, {"artifact":remote})
        self.assertEqual(len(result["materialized_replicas"]), 2)
        for replica in result["materialized_replicas"]:
            self.assertTrue(Path(replica["path"]).is_relative_to(attempt))
            self.assertTrue(Path(replica["manifest_path"]).is_relative_to(attempt))
            document = __import__("json").loads(Path(replica["manifest_path"]).read_text())
            self.assertNotIn("path", document)
            self.assertNotIn("dependency_bindings", document)
        verify(result["outputs"]["data"])
        (Path(direct["path"]) / "data").write_bytes(b"other")
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            verify(result["outputs"]["data"])

    def test_a_dependency_cannot_claim_a_new_copy_outside_the_assignment(self):
        child = self.make("checked-child")
        other = self.make("ungranted-copy")
        attempt = self.root / "attempt"; attempt.mkdir()
        view = attempt / "view"; view.mkdir(); (view / "data").write_bytes(b"view")
        parent = artifact("dataset", view, format="fixture-view", dependencies=[self.reference(child)])
        parent["dependency_bindings"] = {"source":other}
        with self.assertRaisesRegex(ValueError, "dependency copies must stay inside"):
            validate_result({"schema_version":1,"outputs":{"data":parent}},
                {"outputs":[{"key":"data","type":"dataset"}]}, attempt, {"source":child})


if __name__ == "__main__": unittest.main()

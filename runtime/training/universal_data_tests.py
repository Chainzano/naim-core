"""Check split preservation and artifact transfer on real files, without models."""
import copy
import json
import os
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from artifact_transfer import materialize, verify
from dataset_preparation import write_prepared
from executor_sdk import artifact, checksum
from executors.core_manifest import build
from executor_runtime import validate_manifest, validate_result


class Rows(list):
    @property
    def column_names(self):
        return list(self[0]) if self else []
    def sort(self, column):
        return Rows(sorted(self, key=lambda row: row[column]))


class UniversalDataTests(unittest.TestCase):
    def test_prepared_file_input_is_reused_and_registered_without_copy(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            payload = root / "inputs/version/payload"
            payload.mkdir(parents=True)
            file = payload / "rows.jsonl"
            file.write_text('{"text":"kept"}\n')
            operation = {"outputs": [{"key": "data", "type": "dataset"}]}
            checked = validate_result({"schema_version": 1, "outputs": {
                "data": artifact("dataset", file, format="records")}}, operation, root, {})["outputs"]["data"]
            environment = {"NAIM_EXECUTOR_OUTPUT": str(root)}
            with patch.dict(os.environ, environment), patch("artifact_transfer.shutil.copyfile", side_effect=AssertionError("unexpected copy")):
                moved = materialize(checked, root / "materialized")
            self.assertEqual(Path(moved["path"]), file)
            self.assertTrue(Path(moved["path"]).is_file())
            self.assertFalse((root / "materialized").exists())
            report = validate_result({"schema_version": 1, "outputs": {"report": {"kind": "report", "valid": True}}},
                {"outputs": [{"key": "report", "type": "report"}]}, root, {"data": checked})
            self.assertEqual(len(report["materialized_replicas"]), 1)
            self.assertEqual(report["materialized_replicas"][0]["sha256"], checked["sha256"])
            self.assertTrue(Path(report["materialized_replicas"][0]["manifest_path"]).is_relative_to(root))

    def test_local_single_file_materialization_preserves_file_shape(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "source"; source.mkdir()
            file = source / "weights.bin"; file.write_bytes(b"weights")
            selected = artifact("model", file)
            with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(root / "consumer")}):
                moved = materialize(selected, root / "consumer/prepared")
            self.assertEqual(Path(moved["path"]).read_bytes(), b"weights")
            self.assertTrue(Path(moved["path"]).is_file())
            self.assertEqual(moved["sha256"], selected["sha256"])
            verify(moved)

    def test_unchanged_files_use_receipts_but_same_size_replacement_is_rejected(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            weights = source / "weights"; weights.write_bytes(b"original")
            descriptor = artifact("model", source)
            opened, original_open = [], Path.open
            def traced(path, mode="r", *args, **kwargs):
                if path.resolve() == weights.resolve() and mode == "rb": opened.append(path)
                return original_open(path, mode, *args, **kwargs)
            with patch.dict(os.environ, {"NAIM_TRAINING_VERIFICATION_ROOT": str(root / "receipts")}), patch.object(Path, "open", traced):
                verify(descriptor)
                self.assertEqual(len(opened), 1)
                opened.clear()
                verify(descriptor)
                self.assertEqual(opened, [])
                stamp = weights.stat()
                weights.write_bytes(b"modified")
                os.utime(weights, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
                with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                    verify(descriptor)
                self.assertEqual(len(opened), 1)

    def test_one_changed_link_rechecks_only_that_file_and_still_rejects_changed_bytes(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve(); source = root / "source"; source.mkdir()
            weights = source / "weights"; weights.write_bytes(b"frozen weights")
            config = source / "config"; config.write_bytes(b"original")
            descriptor = artifact("model", source)
            opened, original_open = [], Path.open

            def traced(path, mode="r", *args, **kwargs):
                if path.parent == source and mode == "rb": opened.append(path.name)
                return original_open(path, mode, *args, **kwargs)

            with patch.dict(os.environ, {"NAIM_TRAINING_VERIFICATION_ROOT": str(root / "receipts")}), \
                    patch.object(Path, "open", traced):
                verify(descriptor)
                opened.clear()
                before = config.stat()
                os.link(config, root / "another-config-link")
                self.assertNotEqual(before.st_ctime_ns, config.stat().st_ctime_ns)
                verify(descriptor)
                self.assertEqual(opened, ["config"])
                opened.clear()
                before = config.stat()
                config.write_bytes(b"modified")
                os.utime(config, ns=(before.st_atime_ns, before.st_mtime_ns))
                with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                    verify(descriptor)
                self.assertEqual(opened, ["config"])

    def params(self, **changes):
        return {"split_mode": "preserve", "field_mapping": {"text": "text"}, "deduplicate": True,
                "seed": 42, "validation_fraction": .2, "test_fraction": .2, **changes}

    def test_default_manifest_is_valid_and_declares_source_mounts(self):
        manifest = build("example.invalid/core@sha256:" + "a" * 64)
        validate_manifest(manifest)
        self.assertEqual(manifest["operations"][0]["mounts"][0]["parameter"], "source")

    def test_official_held_out_rows_are_retained_and_train_overlap_removed(self):
        with tempfile.TemporaryDirectory() as temp, patch("dataset_preparation.stopped", return_value=False):
            root = Path(temp)
            sources = {"train": Rows([{"text": "train"}, {"text": "dev"}, {"text": "train"}]),
                       "validation": Rows([{"text": "dev"}, {"text": "dev"}]), "test": Rows([{"text": "test"}])}
            result = write_prepared(sources, self.params(), root / "prepared", root)
            self.assertEqual(result["splits"], {"train": 1, "validation": 2, "test": 1})
            self.assertEqual(result["excluded_training_rows"], 2)
            self.assertEqual((root / "prepared/validation.jsonl").read_text().count("\n"), 2)

    def test_group_partition_is_repeatable_and_disjoint(self):
        with tempfile.TemporaryDirectory() as temp, patch("dataset_preparation.stopped", return_value=False):
            root = Path(temp)
            sources = {"train": Rows([{"text": str(index), "speaker": str(index // 3)} for index in range(300)])}
            params = self.params(split_mode="create", field_mapping={"text": "text", "speaker": "speaker"}, group_column="speaker")
            write_prepared(sources, params, root / "a", root)
            write_prepared(sources, params, root / "b", root)
            groups = []
            for split in ["train", "validation", "test"]:
                self.assertEqual((root / f"a/{split}.jsonl").read_bytes(), (root / f"b/{split}.jsonl").read_bytes())
                groups.append({json.loads(line)["speaker"] for line in (root / f"a/{split}.jsonl").read_text().splitlines()})
            self.assertFalse(groups[0] & groups[1] or groups[0] & groups[2] or groups[1] & groups[2])

    def test_media_bytes_are_retained_inside_the_dataset(self):
        with tempfile.TemporaryDirectory() as temp, patch("dataset_preparation.stopped", return_value=False):
            root = Path(temp)
            sources = {split: Rows([{"media": {"bytes": split.encode(), "path": "clip.wav"}}]) for split in ["train", "validation", "test"]}
            write_prepared(sources, self.params(field_mapping={"audio": "media"}), root / "prepared", root)
            row = json.loads((root / "prepared/train.jsonl").read_text())
            self.assertEqual((root / "prepared" / row["audio"]["path"]).read_bytes(), b"train")

    def test_archive_materialization_and_compact_manifest_keep_identity(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "source"
            payload = source / "prepared"
            payload.mkdir(parents=True)
            (payload / "rows.jsonl").write_text('{"text":"kept"}\n')
            value = artifact("dataset", payload)
            operation = {"outputs": [{"key": "data", "type": "dataset"}]}
            checked = validate_result({"schema_version": 1, "outputs": {"data": value}}, operation, source, {})["outputs"]["data"]
            self.assertNotIn("files", checked)
            archive = root / "output.tar"
            with tarfile.open(archive, "w") as target:
                for file in source.iterdir(): target.add(file, arcname=file.name)
            checked["artifact_relative_path"] = "prepared"
            checked["transfer"] = {"archive_path": str(archive), "archive_sha256": checksum(archive)}
            environment = {"NAIM_EXECUTOR_OUTPUT": str(root), "NAIM_TRAINING_JOB_ID": "transfer", "NAIM_EXECUTOR_ASSIGNMENT": "1", "NAIM_EXECUTOR_NODE": "compute"}
            with patch.dict(os.environ, environment):
                moved = materialize(checked, root / "moved")
            self.assertEqual(moved["sha256"], checked["sha256"])
            self.assertEqual(moved["verified_node"], "compute")
            self.assertNotIn("transfer", moved)
            self.assertEqual((root / "moved/rows.jsonl").read_bytes(), (payload / "rows.jsonl").read_bytes())

    def test_tampered_archive_is_not_extracted(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            archive = root / "data.tar"
            archive.write_bytes(b"changed")
            value = {"kind": "dataset", "sha256": "a" * 64, "artifact_relative_path": "prepared",
                     "transfer": {"archive_path": str(archive), "archive_sha256": "b" * 64}}
            with self.assertRaisesRegex(ValueError, "archive checksum"):
                materialize(value, root / "moved")


if __name__ == "__main__":
    unittest.main()

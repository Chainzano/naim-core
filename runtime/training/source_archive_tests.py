"""Check actual archive bytes, media paths and preflight rejection without models."""
import io
import json
import os
from pathlib import Path
import stat
import tarfile
import tempfile
import unittest
from unittest.mock import patch
import zipfile

from executor_sdk import artifact
from source_archive import unpack


class SourceArchiveTests(unittest.TestCase):
    def test_remote_file_selection_is_separate_from_archive_member_selection(self):
        from executors.core_manifest import build
        from executor_runtime import validate_manifest
        manifest = build("example.invalid/runtime@sha256:" + "a" * 64)
        validate_manifest(manifest)
        plan = next(item for item in manifest["plans"] if item["id"] == "prepare_archive_dataset")
        source = next(node for node in plan["graph"]["nodes"] if node["id"] == "source")
        unpack_node = next(node for node in plan["graph"]["nodes"] if node["id"] == "unpack")
        self.assertEqual(source["settings"]["parameters"]["include_patterns"], {"$input": "include_patterns"})
        self.assertEqual(unpack_node["settings"]["parameters"]["member_patterns"], {"$input": "member_patterns"})

    def test_entry_budget_is_explicit_and_checked_before_extraction(self):
        value = self.package("tar", [("dataset/one", b"one"), ("dataset/two", b"two")])
        value["parameters"]["max_entries"] = 1
        with self.assertRaisesRegex(ValueError, "too many entries"):
            unpack(value, self.output)
        self.assertFalse((self.output / "unpacked").exists())
        value["parameters"]["max_entries"] = 2
        self.assertEqual(len(unpack(value, self.output)["files"]), 2)

    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(); self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.output = self.root / "action"; self.output.mkdir()
        environment = patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(self.output),
            "NAIM_TRAINING_JOB_ID": "unpack", "NAIM_EXECUTOR_ASSIGNMENT": "1",
            "NAIM_TRAINING_VERIFICATION_ROOT": str(self.root / "receipts")})
        environment.start(); self.addCleanup(environment.stop)

    def package(self, kind, entries):
        source = self.root / ("source.zip" if kind == "zip" else "source.tar.gz")
        if kind == "zip":
            with zipfile.ZipFile(source, "w", compression=zipfile.ZIP_DEFLATED) as writer:
                for name, data in entries: writer.writestr(name, data)
        else:
            with tarfile.open(source, "w:gz") as writer:
                for name, data in entries:
                    info = tarfile.TarInfo(name); info.size = len(data)
                    writer.addfile(info, io.BytesIO(data))
        return {"inputs": {"dataset": artifact("dataset", source, provenance={"configuration": "kept"})},
                "parameters": {"member_root": "dataset", "max_expanded_gib": 1}}

    def test_zip_and_compressed_tar_retain_records_media_and_source_identity(self):
        for kind in ("zip", "tar"):
            with self.subTest(kind=kind):
                row = json.dumps({"audio": "audio/clip.wav", "text": "Пример речи"}).encode()
                value = self.package(kind, [("dataset/train.jsonl", row), ("dataset/audio/clip.wav", b"media bytes"), ("other.txt", b"excluded")])
                result = unpack(value, self.output)
                root = Path(result["path"])
                self.assertEqual((root / "train.jsonl").read_bytes(), row)
                self.assertEqual((root / "audio/clip.wav").read_bytes(), b"media bytes")
                self.assertFalse((root / "other.txt").exists())
                self.assertEqual(result["provenance"]["source_artifact_id"], value["inputs"]["dataset"]["sha256"])
                self.assertEqual(result["provenance"]["configuration"], "kept")
                __import__("shutil").rmtree(root)

    def test_unsafe_unselected_paths_duplicates_and_directory_conflicts_fail_before_writes(self):
        for kind in ("zip", "tar"):
            for bad in ("../escape", "/absolute", "C:/escape", "directory\\escape", "dataset/good", "dataset/good/child"):
                with self.subTest(kind=kind, name=bad):
                    value = self.package(kind, [("dataset/good", b"kept"), (bad, b"bad")])
                    with self.assertRaises(ValueError): unpack(value, self.output)
                    self.assertFalse((self.output / "unpacked").exists())

    def test_file_patterns_extract_metadata_and_still_check_unselected_paths(self):
        for kind in ["zip", "tar"]:
            with self.subTest(kind=kind):
                value = self.package(kind, [("dataset/train.jsonl", b"{}"), ("dataset/audio/clip.wav", b"audio")])
                value["parameters"]["member_patterns"] = ["*.jsonl"]
                result = unpack(value, self.output)
                self.assertEqual([row["path"] for row in result["files"]], ["train.jsonl"])
                self.assertEqual(result["provenance"]["member_patterns"], ["*.jsonl"])
                __import__("shutil").rmtree(result["path"])
                value = self.package(kind, [("dataset/train.jsonl", b"{}"), ("../bad.wav", b"audio")])
                value["parameters"]["member_patterns"] = ["*.jsonl"]
                with self.assertRaises(ValueError):
                    unpack(value, self.output)
                self.assertFalse((self.output / "unpacked").exists())

    def test_unselected_links_are_rejected_in_both_formats(self):
        for kind in ("zip", "tar"):
            with self.subTest(kind=kind):
                value = self.package(kind, [("dataset/data.jsonl", b"{}")])
                source = Path(value["inputs"]["dataset"]["path"])
                if kind == "zip":
                    with zipfile.ZipFile(source, "a") as writer:
                        link = zipfile.ZipInfo("unselected/link"); link.create_system = 3
                        link.external_attr = (stat.S_IFLNK | 0o777) << 16
                        writer.writestr(link, "outside")
                else:
                    with tarfile.open(source, "w:gz") as writer:
                        link = tarfile.TarInfo("unselected/link"); link.type = tarfile.SYMTYPE; link.linkname = "outside"
                        writer.addfile(link)
                value["inputs"]["dataset"] = artifact("dataset", source)
                with self.assertRaisesRegex(ValueError, "regular files"): unpack(value, self.output)
                self.assertFalse((self.output / "unpacked").exists())

    def test_explicit_tar_alias_skip_keeps_only_real_files_and_counts_headers(self):
        value = self.package("tar", [])
        source = Path(value["inputs"]["dataset"]["path"])
        with tarfile.open(source, "w:gz") as writer:
            info = tarfile.TarInfo("dataset/manifest.jsonl"); info.size = 2
            writer.addfile(info, io.BytesIO(b"{}"))
            for name, kind, target in [("dataset/alias", tarfile.SYMTYPE, "manifest.jsonl"),
                                       ("dataset/hard", tarfile.LNKTYPE, "dataset/manifest.jsonl")]:
                info = tarfile.TarInfo(name); info.type = kind; info.linkname = target
                writer.addfile(info)
        value["inputs"]["dataset"] = artifact("dataset", source)
        value["parameters"].update(skip_tar_links=True, max_entries=2)
        with self.assertRaisesRegex(ValueError, "too many entries"):
            unpack(value, self.output)
        self.assertFalse((self.output / "unpacked").exists())
        value["parameters"]["max_entries"] = 3
        output = unpack(value, self.output)
        self.assertEqual([row["path"] for row in output["files"]], ["manifest.jsonl"])
        self.assertEqual(output["provenance"]["skipped_tar_links"], 2)
        self.assertFalse((Path(output["path"]) / "alias").exists())

    def test_skipped_tar_links_still_reject_unsafe_targets(self):
        for name in ["../outside", "/outside", "C:/outside", "bad\\target"]:
            value = self.package("tar", [])
            source = Path(value["inputs"]["dataset"]["path"])
            with tarfile.open(source, "w:gz") as writer:
                info = tarfile.TarInfo("unselected/link"); info.type = tarfile.SYMTYPE; info.linkname = name
                writer.addfile(info)
            value["inputs"]["dataset"] = artifact("dataset", source)
            value["parameters"]["skip_tar_links"] = True
            with self.assertRaises(ValueError):
                unpack(value, self.output)
            self.assertFalse((self.output / "unpacked").exists())

    def test_size_space_missing_directory_changed_input_and_stop_cannot_publish(self):
        value = self.package("zip", [("dataset/data.jsonl", b"large" * 100)])
        with self.assertRaisesRegex(ValueError, "size limit"):
            unpack({**value, "parameters": {**value["parameters"], "max_expanded_gib": 1e-9}}, self.output)
        usage = __import__("shutil").disk_usage(self.output)
        with patch("source_archive.shutil.disk_usage", return_value=usage._replace(free=1)):
            with self.assertRaisesRegex(ValueError, "free space"): unpack(value, self.output)
        with self.assertRaisesRegex(ValueError, "missing or empty"):
            unpack({**value, "parameters": {**value["parameters"], "member_root": "missing"}}, self.output)
        with patch("source_archive.stopped", return_value=True):
            with self.assertRaises(InterruptedError): unpack(value, self.output)
        source = Path(value["inputs"]["dataset"]["path"]); source.write_bytes(b"x" * source.stat().st_size)
        with self.assertRaisesRegex(ValueError, "checksum mismatch"): unpack(value, self.output)
        self.assertFalse((self.output / "unpacked").exists())

    def test_input_change_during_extraction_cannot_publish_an_artifact(self):
        value = self.package("zip", [("dataset/data.jsonl", b"{}")])
        source = Path(value["inputs"]["dataset"]["path"])
        original = zipfile.ZipFile.open
        def changed(handle, *args, **kwargs):
            with source.open("ab") as writer: writer.write(b"changed")
            return original(handle, *args, **kwargs)
        with patch.object(zipfile.ZipFile, "open", changed):
            with self.assertRaisesRegex(ValueError, "changed during expansion"):
                unpack(value, self.output)


if __name__ == "__main__": unittest.main()

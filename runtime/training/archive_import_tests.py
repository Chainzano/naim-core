"""Check real package restoration, containment and native dataset conversion."""
import io
import json
import os
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from archive_import import restore
from executor_sdk import artifact, checksum


class ArchiveImportTests(unittest.TestCase):
    def setUp(self):
        self.directory = tempfile.TemporaryDirectory(); self.addCleanup(self.directory.cleanup)
        self.root = Path(self.directory.name)
        self.output = self.root / "operation"; self.output.mkdir()
        self.env = patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(self.output), "NAIM_TRAINING_JOB_ID": "restore", "NAIM_EXECUTOR_ASSIGNMENT": "1"})
        self.env.start(); self.addCleanup(self.env.stop)

    def package(self, entries):
        path = self.root / "package.tar"
        with tarfile.open(path, "w") as writer:
            for name, payload in entries:
                item = tarfile.TarInfo(name)
                if isinstance(payload, bytes):
                    item.size = len(payload); writer.addfile(item, io.BytesIO(payload))
                else:
                    item.type, item.linkname = payload; writer.addfile(item)
        return {"archive_path": str(path), "archive_sha256": checksum(path), "artifact_kind": "model",
                "artifact_format": "fixture-model", "member_root": "asr", "family": "stt", "source_job_id": "previous"}

    def test_selects_exact_model_directory_without_claiming_acceptance(self):
        params = self.package([("asr/reader.safetensors", b"weights"), ("asr/config.json", b"{}"), ("report.json", b"not model data")])
        output = restore(params, self.output)
        self.assertEqual({p["path"] for p in output["files"]}, {"reader.safetensors", "config.json"})
        self.assertEqual(output["provenance"]["archive_sha256"], params["archive_sha256"])
        self.assertEqual(output["provenance"]["source_job_id"], "previous")
        self.assertNotIn("acceptance", output); self.assertNotIn("complete", output)

    def test_unsafe_members_and_duplicate_names_are_rejected_before_writes(self):
        for name, payload in [("../escape", b"bad"), ("/absolute", b"bad"), ("unselected/link", (tarfile.SYMTYPE, "outside")), ("asr/hard", (tarfile.LNKTYPE, "outside")), ("asr/fifo", (tarfile.FIFOTYPE, "")), ("asr/weights", b"duplicate")]:
            with self.subTest(name=name, payload=payload):
                params = self.package([("asr/weights", b"good"), (name, payload)])
                output = self.output / str(len(list(self.output.iterdir())))
                with self.assertRaises(ValueError): restore(params, output)
                self.assertFalse(list((output / "restored").rglob("*")))

    def test_checksum_space_and_missing_member_fail(self):
        params = self.package([("asr/weights", b"weights")])
        with self.assertRaisesRegex(ValueError, "checksum"):
            restore({**params, "archive_sha256": "0" * 64}, self.output / "checksum")
        with self.assertRaisesRegex(ValueError, "missing or empty"):
            restore({**params, "member_root": "other"}, self.output / "missing")
        usage = __import__("shutil").disk_usage(self.root)
        with patch("archive_import.shutil.disk_usage", return_value=usage._replace(free=1)):
            with self.assertRaisesRegex(ValueError, "free space"): restore(params, self.output / "space")

    def test_archive_change_and_stop_cannot_publish_a_result(self):
        params = self.package([("asr/weights", b"weights")])
        original = tarfile.open; calls = 0
        def changing(*args, **kwargs):
            nonlocal calls
            calls += 1
            if calls == 2:
                with Path(params["archive_path"]).open("ab") as writer: writer.write(b"changed")
            return original(*args, **kwargs)
        with patch("archive_import.tarfile.open", side_effect=changing):
            with self.assertRaisesRegex(ValueError, "changed during import"): restore(params, self.output / "changed")
        with patch("archive_import.stopped", return_value=True):
            with self.assertRaises(InterruptedError): restore(params, self.output / "stopped")

    def native_package(self, *, extra=False, corrupt=False):
        data = self.root / "source"; data.mkdir()
        for split in ["train", "validation", "test"]:
            (data / (split + ".wav")).write_bytes(split.encode())
            row = {"audio_path": split + ".wav", "text": split + " word", "language": "en"}
            (data / (split + ".jsonl")).write_text(json.dumps(row) + "\n")
        files = artifact("dataset", data)["files"]
        if corrupt: files[0]["sha256"] = "0" * 64
        version = {"format": "naim-speech-dataset-v1", "files": files,
                   "quality": {"valid": True, "splits": {key: {"rows": 1} for key in ["train", "validation", "test"]}}}
        manifest = data / "dataset-version.json"; manifest.write_text(json.dumps(version))
        entries = [(p.name, p.read_bytes()) for p in data.iterdir()]
        if extra: entries.append(("unlisted.json", b"{}"))
        params = self.package(entries)
        return {**params, "member_root": "", "artifact_kind": "dataset", "artifact_format": version["format"], "dataset_manifest_sha256": checksum(manifest)}

    def test_native_dataset_preserves_splits_and_builds_training_only_vocabulary(self):
        params = self.native_package()
        output = restore(params, self.output)
        self.assertEqual(output["splits"], {"train": 1, "validation": 1, "test": 1})
        self.assertEqual(output["native_manifest_sha256"], params["dataset_manifest_sha256"])
        self.assertEqual(json.loads((Path(output["path"]) / "words.json").read_text()), ["<unk>", "train", "word"])

    def test_native_manifest_file_list_and_checksums_are_enforced(self):
        params = self.native_package(extra=True)
        with self.assertRaisesRegex(ValueError, "file list"): restore(params, self.output / "extra")
        params["dataset_manifest_sha256"] = "0" * 64
        with self.assertRaisesRegex(ValueError, "version checksum"): restore(params, self.output / "manifest")

    def test_native_contents_must_match_their_recorded_file_hashes(self):
        params = self.native_package(corrupt=True)
        with self.assertRaisesRegex(ValueError, "checksum mismatch"): restore(params, self.output)


if __name__ == "__main__": unittest.main()

"""Check declared metadata files without claiming media or model verification."""
import copy
import hashlib
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from artifact_transfer import verify, verify_selected
from executor_sdk import artifact
from input_verification import verification_receipt


class MetadataVerificationTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        environment = patch.dict(os.environ, {"NAIM_TRAINING_VERIFICATION_ROOT": str(self.root / "receipts")})
        environment.start()
        self.addCleanup(environment.stop)

    def make(self, name="data", **metadata):
        root = self.root / name
        root.mkdir()
        (root / "train.jsonl").write_text('{"text":"checked"}\n')
        (root / "audio.wav").write_bytes(b"audio")
        return artifact("dataset", root, format="records", **metadata)

    def test_missing_unused_audio_and_dependency_do_not_block_text_inspection(self):
        child = self.make("child")
        reference = {"key": "source", **{key: child[key] for key in ["kind", "format", "sha256"]}}
        source = self.make(dependencies=[reference])
        source["dependency_bindings"] = {"source": child}
        Path(source["path"], "audio.wav").unlink()
        Path(child["path"], "audio.wav").unlink()
        self.assertEqual(verify_selected(source, ["train.jsonl"])["sha256"], source["sha256"])
        with self.assertRaisesRegex(ValueError, "file set changed"):
            verify(source)

    def test_selected_check_cannot_replace_a_full_receipt_or_hide_media_corruption(self):
        source = self.make()
        verify(source)
        full_receipt = verification_receipt(source["path"], source["sha256"])
        previous = full_receipt.read_bytes()
        verify_selected(source, ["train.jsonl"])
        self.assertEqual(full_receipt.read_bytes(), previous)
        Path(source["path"], "audio.wav").write_bytes(b"other")
        verify_selected(source, ["train.jsonl"])
        self.assertEqual(full_receipt.read_bytes(), previous)
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            verify(source)

    def test_requested_names_and_full_manifest_identity_are_checked(self):
        source = self.make()
        for names in [[], "train.jsonl", ["train.jsonl", "train.jsonl"], ["../train.jsonl"], ["missing.json"]]:
            with self.subTest(names=names), self.assertRaises(ValueError):
                verify_selected(source, names)
        changed = copy.deepcopy(source)
        changed["files"][0]["sha256"] = "a" * 64
        with self.assertRaisesRegex(ValueError, "manifest identity changed"):
            verify_selected(changed, ["train.jsonl"])
        target = Path(source["path"], "train.jsonl")
        stamp = target.stat()
        original = target.read_bytes()
        verify_selected(source, ["train.jsonl"])
        target.write_bytes(original.replace(b"checked", b"changed"))
        os.utime(target, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
        with self.assertRaisesRegex(ValueError, "checksum mismatch"):
            verify_selected(source, ["train.jsonl"])

    def test_selected_file_links_and_directory_links_are_rejected(self):
        source = self.make()
        root = Path(source["path"])
        target = root / "train.jsonl"
        target.rename(root / "original.jsonl")
        target.symlink_to(root / "original.jsonl")
        with self.assertRaisesRegex(ValueError, "must not contain links"):
            verify_selected(source, ["train.jsonl"])
        link = self.root / "link"
        link.symlink_to(root, target_is_directory=True)
        with self.assertRaisesRegex(ValueError, "root link"):
            verify_selected({**source, "path": str(link)}, ["train.jsonl"])

    def test_teacher_entrypoint_works_with_cold_metadata_and_unavailable_weights_or_audio(self):
        from speech_teacher import FORMAT
        from speech_teacher_audit import main
        data = self.make()
        row = {"pcm_sha256": "a" * 64, "sha256": "b" * 64, "language": "ru", "text": "да"}
        Path(data["path"], "train.jsonl").write_text(json.dumps(row) + "\n")
        data = artifact("dataset", data["path"], format="naim-speech-dataset-v1")
        model = self.root / "model"
        model.mkdir()
        (model / "asr-config.json").write_text('{"decoder":"word_embeddings"}')
        (model / "words.json").write_text('["<unk>","да"]')
        (model / "reader.safetensors").write_bytes(b"unread fixture weights")
        model = artifact("model", model, format="gemma-audio-reader-v1")
        teacher = self.root / "teacher"
        teacher.mkdir()
        (teacher / "targets.json").write_text(json.dumps({"format": FORMAT, "complete": True,
            "dataset_id": data["sha256"], "teacher_model_id": "teacher", "split": "train", "languages": ["ru"], "rows": 1}))
        (teacher / "targets.jsonl").write_text(json.dumps({**row, "source_sha256": row["sha256"]}) + "\n")
        teacher = artifact("dataset", teacher, format=FORMAT)
        Path(data["path"], "audio.wav").unlink()
        Path(model["path"], "reader.safetensors").unlink()
        request = {"inputs": {"dataset": data, "teacher_targets": teacher, "model": model}}
        reports = []
        with patch("executor_sdk.request", return_value=request), patch("executor_sdk.result", side_effect=reports.append), \
                patch("executors.framework_support.FrameworkProgress") as progress, \
                patch("executors.speech_inputs.stopped", return_value=False):
            progress.return_value.should_stop.return_value = False
            main()
        report = reports[0]["report"]
        total = next(group for group in report["evaluation"]["groups"] if group["group"] == "all")
        self.assertEqual(total["usable_exact_agreement"], 1)
        self.assertFalse(report["acceptance_eligible"])
        self.assertIn("metadata files only", report["input_verification_scope"])
        self.assertEqual(report["dataset_manifest_sha256"], data["sha256"])


if __name__ == "__main__":
    unittest.main()

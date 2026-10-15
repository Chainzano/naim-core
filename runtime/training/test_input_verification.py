import hashlib
import json
import tempfile
import unittest
from pathlib import Path

from input_verification import verify_files


class InputVerificationTests(unittest.TestCase):
    def test_verified_files_detect_later_content_change(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data").write_bytes(b"audio")
            files = [{"path": "data", "size_bytes": 5, "sha256": hashlib.sha256(b"audio").hexdigest()}]
            verify_files(root, files, "version")
            before = (root / ".naim-verified-files.json").read_bytes()
            verify_files(root, files, "version")
            self.assertEqual(before, (root / ".naim-verified-files.json").read_bytes())
            (root / "data").write_bytes(b"other")
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                verify_files(root, files, "version")

    def test_version_cannot_reference_files_outside_its_root(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "version"
            root.mkdir()
            (root.parent / "outside").write_bytes(b"x")
            with self.assertRaisesRegex(ValueError, "leaves its version root"):
                verify_files(root, [{"path": "../outside", "sha256": "unused"}], "version")

    def test_changed_file_metadata_requires_a_new_full_check(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            data = root / "data"
            data.write_bytes(b"same")
            files = [{"path": "data", "sha256": hashlib.sha256(b"same").hexdigest()}]
            verify_files(root, files, "version")
            original = json.loads((root / ".naim-verified-files.json").read_text())
            data.write_bytes(b"same")
            verify_files(root, files, "version")
            checked = json.loads((root / ".naim-verified-files.json").read_text())
            self.assertNotEqual(original, checked)


if __name__ == "__main__":
    unittest.main()

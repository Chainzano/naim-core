import hashlib
import io
import tarfile
import tempfile
import unittest
from pathlib import Path

from speech_dataset import check_splits, extract
from speech_text import normalize


class DatasetTests(unittest.TestCase):
    def test_split_leak_is_rejected(self):
        row = {"text": "Hello", "speaker_id": "one", "pcm_sha256": "abc"}
        with self.assertRaisesRegex(ValueError, "overlap"):
            check_splits({"train": [row], "test": [row]})

    def test_text_matches_are_reported_without_changing_official_tests(self):
        self.assertEqual(check_splits({"train": [{"text": "Hello!"}],
                                      "test": [{"text": "hello"}]}), {"train/test": 1})

    def test_archive_cannot_leave_staging(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = root / "bad.tar.gz"
            with tarfile.open(archive, "w:gz") as writer:
                item = tarfile.TarInfo("../escape")
                item.size = 1
                writer.addfile(item, io.BytesIO(b"x"))
            with self.assertRaisesRegex(ValueError, "unsafe"):
                extract(archive, root / "out")
            self.assertFalse((root / "escape").exists())

    def test_extraction_is_complete_and_reusable(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            archive = root / "good.tar.gz"
            with tarfile.open(archive, "w:gz") as writer:
                item = tarfile.TarInfo("data/a.txt")
                item.size = 1
                writer.addfile(item, io.BytesIO(b"x"))
            extract(archive, root / "out")
            extract(archive, root / "out")
            self.assertEqual((root / "out/data/a.txt").read_text(), "x")

    def test_normalization_preserves_word_identity(self):
        self.assertEqual(normalize("DON’T, change ２０２６."), "don't change 2026")


if __name__ == "__main__":
    unittest.main()

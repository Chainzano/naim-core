import hashlib
import io
import json
import tarfile
import tempfile
import unittest
from pathlib import Path

from speech_dataset import check_splits, digest, extract, materialize, publish_archive, read_normalized_audio
from speech_text import normalize


class DatasetTests(unittest.TestCase):
    def test_floating_wav_keeps_its_signal(self):
        try:
            import numpy as np
            import soundfile as sf
        except ImportError:
            self.skipTest("audio dependencies are checked in the training image")
        original = np.array([0.0, 0.125, -0.25, 0.5], dtype=np.float32)
        stream = io.BytesIO()
        sf.write(stream, original, 16000, format="WAV", subtype="FLOAT")
        stream.seek(0)
        actual, rate = read_normalized_audio(stream)
        self.assertEqual(rate, 16000)
        np.testing.assert_array_equal(actual[:, 0], original)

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

    def test_published_cache_is_rechecked_for_each_assignment(self):
        class Progress:
            def emit(self, *args, **kwargs):
                pass
            def report(self, *args, **kwargs):
                self.result = kwargs
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source, cache, output = root / "source", root / "cache", root / "run"
            for path in [source, cache, output]:
                path.mkdir()
            (source / "train.jsonl").write_text("data")
            manifest = {"version": "one", "quality": {"valid": True}, "files": [
                {"path": "train.jsonl", "size_bytes": 4, "sha256": digest(source / "train.jsonl")}]}
            (source / "dataset-version.json").write_text(json.dumps(manifest))
            progress = Progress()
            publish_archive({"node_name": "storage", "output_root": str(source),
                "training_config": {"dataset_recipe": {"version": "one"}}}, progress)
            (cache / "dataset.tar").write_bytes(Path(progress.result["dataset_artifact"]["archive_path"]).read_bytes())
            def job(attempt):
                return {"job_id": "reader", "assignment_id": attempt, "dataset_source": "/cache/train.jsonl", "output_root": str(output),
                        "training_config": {"dataset_root": str(cache), "dataset_artifact": progress.result["dataset_artifact"]}}
            materialize(job(1))
            materialize(job(1))  # The other distributed rank uses the same checked input.
            (cache / "prepared/train.jsonl").write_text("bad!")
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                materialize(job(2))


if __name__ == "__main__":
    unittest.main()

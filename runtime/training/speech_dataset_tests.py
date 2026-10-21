import hashlib
import io
import json
import tarfile
import tempfile
import unittest
from pathlib import Path
from unittest.mock import Mock, patch

from speech_dataset import check_splits, digest, extract, materialize, publish_archive, read_normalized_audio
from speech_text import normalize


class DatasetTests(unittest.TestCase):
    def test_missing_feature_cache_stops_before_dataset_materialization(self):
        from input_verification import prepare_inputs
        with tempfile.TemporaryDirectory() as directory:
            job = {"training_config": {"feature_cache_paths": [directory]}}
            with patch("speech_dataset.materialize") as prepare:
                with self.assertRaisesRegex(ValueError, "Restore the published feature cache"):
                    prepare_inputs(job, None)
                prepare.assert_not_called()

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
            def should_stop(self):
                return False
            def emit(self, *args, **kwargs):
                pass
            def report(self, *args, **kwargs):
                self.result = kwargs
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source, cache, output = root / "source", root / "cache", root / "run"
            for path in [source, cache, output]:
                path.mkdir()
            data = json.dumps({"text": "data"})
            (source / "train.jsonl").write_text(data)
            manifest = {"format": "naim-speech-dataset-v1", "version": "one", "quality": {"valid": True}, "files": [
                {"path": "train.jsonl", "size_bytes": len(data), "sha256": digest(source / "train.jsonl")}]}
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
            # A retained, checked version does not need its transfer copy.
            (cache / "dataset.tar").unlink()
            materialize(job(2))
            (cache / "prepared/train.jsonl").write_text(data.replace("data", "bad!"))
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                materialize(job(3))
            (cache / "prepared/dataset-version.json").write_text("{}")
            with self.assertRaisesRegex(ValueError, "cached dataset version differs"):
                materialize(job(4))

    def test_checksum_stop_does_not_publish_a_digest(self):
        class Stop:
            def __init__(self):
                self.bytes = []
            def verification_progress(self, path, done, total):
                self.bytes.append(done)
                if done:
                    raise InterruptedError("stop requested")
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "input"
            with path.open("wb") as stream:
                stream.truncate(8 * 1024 * 1024 + 1)
            progress = Stop()
            with self.assertRaisesRegex(InterruptedError, "stop requested"):
                digest(path, progress=progress)
            self.assertEqual(progress.bytes, [0, 8 * 1024 * 1024])

    def test_publication_and_materialization_reject_corrupt_recording_references(self):
        for failure in ["duplicate audio reference", "audio row checksum"]:
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                source, cache, output = (root / name for name in ["source", "cache", "output"])
                for path in [source, cache, output]:
                    path.mkdir()
                (source / "clip.wav").write_bytes(b"last waveform")
                row = {"audio_path": "clip.wav", "text": "source", "language": "ru", "sha256": digest(source / "clip.wav")}
                rows = [row, row] if failure == "duplicate audio reference" else [{**row, "sha256": "0" * 64}]
                (source / "train.jsonl").write_text("\n".join(json.dumps(value) for value in rows))
                manifest = {"format": "naim-speech-dataset-v1", "version": "bad", "quality": {"valid": True}, "files": [
                    {"path": p.name, "size_bytes": p.stat().st_size, "sha256": digest(p)} for p in source.iterdir()]}
                (source / "dataset-version.json").write_text(json.dumps(manifest))
                progress = Mock(); progress.should_stop.return_value = False
                with self.assertRaisesRegex(ValueError, failure):
                    publish_archive({"node_name": "storage", "output_root": str(source),
                        "training_config": {"dataset_recipe": {"version": "bad"}}}, progress)
                self.assertFalse((source / "dataset-artifact.json").exists())
                # Simulate a former, consistently hashed but invalid published archive.
                with tarfile.open(cache / "dataset.tar", "w") as writer:
                    for path in source.iterdir():
                        writer.add(path, arcname=path.name)
                reference = {"version": "bad", "manifest_sha256": digest(source / "dataset-version.json"),
                             "archive_sha256": digest(cache / "dataset.tar")}
                job = {"job_id": "consume", "assignment_id": 1, "output_root": str(output), "dataset_source": "train.jsonl",
                       "training_config": {"dataset_root": str(cache), "dataset_artifact": reference}}
                with self.assertRaisesRegex(ValueError, failure):
                    materialize(job)
                self.assertFalse((output / "verified-input.json").exists())

    def test_verification_reports_real_bytes_and_honors_budget(self):
        from progress import Progress
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as directory:
            progress = Progress({"job_id": "verify", "output_root": directory,
                                 "training_config": {"max_runtime_seconds": 3}})
            with patch("progress.time.monotonic", return_value=progress.started + 1):
                progress.verification_progress(Path(directory) / "input", 10, 100)
                progress.verification_progress(Path(directory) / "input", 20, 100)
            rows = [json.loads(line) for line in (Path(directory) / "metrics.jsonl").read_text().splitlines()]
            self.assertEqual(len(rows), 1)
            self.assertEqual(rows[0]["verification_file_bytes"], 10)
            with patch("progress.time.monotonic", return_value=progress.started + 4):
                with self.assertRaises(InterruptedError):
                    progress.verification_progress(Path(directory) / "input", 30, 100)
            self.assertEqual(progress.stop_reason, "time_limit")


if __name__ == "__main__":
    unittest.main()

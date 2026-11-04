import hashlib
import json
import os
import tempfile
import unittest
from unittest.mock import Mock, patch
from pathlib import Path

from input_verification import verify_files, verification_receipt


class InputVerificationTests(unittest.TestCase):
    def setUp(self):
        cache = tempfile.TemporaryDirectory()
        self.addCleanup(cache.cleanup)
        environment = patch.dict("os.environ", {"NAIM_TRAINING_VERIFICATION_ROOT": cache.name})
        environment.start()
        self.addCleanup(environment.stop)

    def test_verified_files_detect_later_content_change(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data").write_bytes(b"audio")
            files = [{"path": "data", "size_bytes": 5, "sha256": hashlib.sha256(b"audio").hexdigest()}]
            verify_files(root, files, "version")
            before = verification_receipt(root, "version").read_bytes()
            verify_files(root, files, "version")
            self.assertEqual(before, verification_receipt(root, "version").read_bytes())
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
            original = json.loads(verification_receipt(root, "version").read_text())
            data.write_bytes(b"same")
            verify_files(root, files, "version")
            checked = json.loads(verification_receipt(root, "version").read_text())
            self.assertNotEqual(original, checked)

    def test_receipt_is_external_and_cached_inputs_stay_unchanged(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            data = root / "data"
            data.write_bytes(b"same")
            files = [{"path": "data", "sha256": hashlib.sha256(b"same").hexdigest()}]
            verify_files(root, files, "version")
            self.assertEqual(list(root.iterdir()), [data])
            self.assertFalse(verification_receipt(root, "version").is_relative_to(root))
            original_open = Path.open
            def forbid_rehash(path, *args, **kwargs):
                if path == data:
                    raise AssertionError("unchanged input was read again")
                return original_open(path, *args, **kwargs)
            with patch.object(Path, "open", forbid_rehash):
                verify_files(root, files, "version")
            self.assertEqual(data.read_bytes(), b"same")

    def test_standalone_verification_writes_no_receipt_in_the_source(self):
        with tempfile.TemporaryDirectory() as directory, patch.dict("os.environ"):
            import os
            os.environ.pop("NAIM_TRAINING_VERIFICATION_ROOT", None)
            root = Path(directory)
            (root / "data").write_bytes(b"a")
            verify_files(root, [{"path": "data", "sha256": hashlib.sha256(b"a").hexdigest()}], "version")
            self.assertEqual([path.name for path in root.iterdir()], ["data"])

    def test_native_subset_reuses_checked_artifact_without_reading_payload_again(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            payload = root / "shard"
            payload.write_bytes(b"features")
            (root / "metadata").write_bytes(b"manifest")
            files = [{"path": name, "sha256": hashlib.sha256((root / name).read_bytes()).hexdigest()}
                     for name in ["shard", "metadata"]]
            verify_files(root, files, "artifact")
            original_open = Path.open
            def forbid_rehash(path, *args, **kwargs):
                if path == payload:
                    raise AssertionError("checked shard was read again")
                return original_open(path, *args, **kwargs)
            with patch.object(Path, "open", forbid_rehash):
                verify_files(root, files[:1], "native", verified_version="artifact")
                # A separate CUDA worker needs no knowledge of the source key.
                verify_files(root, files[:1], "native")
            saved = json.loads(verification_receipt(root, "native").read_text())
            self.assertEqual(len(saved["files"]), 1)

    def test_subset_reuse_rejects_changed_payload_even_with_restored_mtime(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            payload = root / "shard"
            payload.write_bytes(b"features")
            files = [{"path": "shard", "sha256": hashlib.sha256(b"features").hexdigest()}]
            verify_files(root, files, "artifact")
            stamp = payload.stat()
            payload.write_bytes(b"modified")
            os.utime(payload, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                verify_files(root, files, "native", verified_version="artifact")
            self.assertFalse(verification_receipt(root, "native").exists())

    def test_subset_requires_matching_hashes_and_a_complete_source_receipt(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "shard").write_bytes(b"features")
            files = [{"path": "shard", "sha256": hashlib.sha256(b"features").hexdigest()}]
            verify_files(root, files, "artifact")
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                verify_files(root, [{**files[0], "sha256": "0" * 64}], "wrong",
                             verified_version="artifact")
            verification_receipt(root, "artifact").write_text('{"incomplete": true}')
            progress = Mock()
            progress.should_stop.return_value = False
            verify_files(root, files, "native", progress, verified_version="artifact")
            progress.verification_progress.assert_called_once()

    def test_concurrent_ranks_share_one_complete_receipt(self):
        import multiprocessing
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data").write_bytes(b"shared" * 1000)
            files = [{"path": "data", "sha256": hashlib.sha256((root / "data").read_bytes()).hexdigest()}]
            context = multiprocessing.get_context("spawn")
            processes = [context.Process(target=verify_files, args=(root, files, "version")) for _ in range(2)]
            for process in processes: process.start()
            for process in processes:
                process.join(10)
                if process.is_alive(): process.terminate(); process.join()
                self.assertEqual(process.exitcode, 0)
            self.assertEqual(json.loads(verification_receipt(root, "version").read_text())["files"][0]["sha256"], files[0]["sha256"])

    def test_lock_wait_reports_progress_and_accepts_cancellation(self):
        import fcntl
        import threading
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data").write_bytes(b"checked")
            files = [{"path": "data", "sha256": hashlib.sha256(b"checked").hexdigest()}]
            receipt = verification_receipt(root, "version")
            receipt.parent.mkdir(parents=True, exist_ok=True)
            waiting, stopped, errors = threading.Event(), threading.Event(), []
            progress = Mock()
            progress.should_stop.side_effect = stopped.is_set
            progress.emit.side_effect = lambda kind, **values: waiting.set() if values.get("phase") == "waiting-input-verification" else None
            def check():
                try:
                    verify_files(root, files, "version", progress)
                except Exception as error:
                    errors.append(error)
            with receipt.with_suffix(".lock").open("a+") as holder:
                fcntl.flock(holder, fcntl.LOCK_EX)
                worker = threading.Thread(target=check)
                worker.start()
                try:
                    self.assertTrue(waiting.wait(3), "no lock-wait progress was emitted")
                    stopped.set()
                    worker.join(3)
                    self.assertFalse(worker.is_alive(), "cancelled verification still waits for the lock")
                    self.assertFalse(receipt.exists())
                    self.assertEqual(len(errors), 1)
                    self.assertIsInstance(errors[0], InterruptedError)
                finally:
                    stopped.set()
                    fcntl.flock(holder, fcntl.LOCK_UN)
                    worker.join(3)

    def test_lock_wait_can_finish_after_the_holder_releases_it(self):
        import fcntl
        import threading
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / "data").write_bytes(b"checked")
            files = [{"path": "data", "sha256": hashlib.sha256(b"checked").hexdigest()}]
            receipt = verification_receipt(root, "version")
            receipt.parent.mkdir(parents=True, exist_ok=True)
            waiting, errors = threading.Event(), []
            progress = Mock()
            progress.should_stop.return_value = False
            progress.emit.side_effect = lambda kind, **values: waiting.set() if values.get("phase") == "waiting-input-verification" else None
            def check():
                try:
                    verify_files(root, files, "version", progress)
                except Exception as error:
                    errors.append(error)
            with receipt.with_suffix(".lock").open("a+") as holder:
                fcntl.flock(holder, fcntl.LOCK_EX)
                worker = threading.Thread(target=check)
                worker.start()
                try:
                    self.assertTrue(waiting.wait(3))
                finally:
                    fcntl.flock(holder, fcntl.LOCK_UN)
                    worker.join(3)
                self.assertFalse(worker.is_alive())
            self.assertEqual(errors, [])
            self.assertTrue(receipt.is_file())

    def test_releasing_a_shared_link_requires_a_second_complete_hash(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "version"
            root.mkdir()
            data, alias = root / "data", root.parent / "other-copy"
            data.write_bytes(b"audio")
            os.link(data, alias)
            progress = Mock()
            progress.should_stop.return_value = False
            progress.verification_progress.side_effect = lambda *args: alias.unlink(missing_ok=True)
            files = [{"path": "data", "sha256": hashlib.sha256(b"audio").hexdigest()}]
            verify_files(root, files, "version", progress)
            self.assertEqual(progress.verification_progress.call_count, 2)
            saved = json.loads(verification_receipt(root, "version").read_text())
            self.assertEqual(saved["files"][0]["ctime"], data.stat().st_ctime_ns)
            progress.verification_progress.reset_mock()
            verify_files(root, files, "version", progress)
            progress.verification_progress.assert_not_called()

    def test_link_change_does_not_hide_a_payload_change_with_restored_mtime(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "version"
            root.mkdir()
            data, alias = root / "data", root.parent / "other-copy"
            data.write_bytes(b"audio")
            os.link(data, alias)
            progress = Mock()
            progress.should_stop.return_value = False

            def change(*args):
                if alias.exists():
                    before = data.stat()
                    alias.unlink()
                    data.write_bytes(b"other")
                    os.utime(data, ns=(before.st_atime_ns, before.st_mtime_ns))

            progress.verification_progress.side_effect = change
            with self.assertRaisesRegex(ValueError, "checksum mismatch"):
                verify_files(root, [{"path": "data", "sha256": hashlib.sha256(b"audio").hexdigest()}], "version", progress)
            self.assertFalse(verification_receipt(root, "version").exists())

    def test_continuous_link_changes_do_not_produce_a_receipt(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory) / "version"
            root.mkdir()
            data, alias = root / "data", root.parent / "other-copy"
            data.write_bytes(b"audio")
            progress = Mock()
            progress.should_stop.return_value = False

            def change(*args):
                if alias.exists():
                    alias.unlink()
                else:
                    os.link(data, alias)

            progress.verification_progress.side_effect = change
            with self.assertRaisesRegex(ValueError, "changed during verification"):
                verify_files(root, [{"path": "data", "sha256": hashlib.sha256(b"audio").hexdigest()}], "version", progress)
            self.assertEqual(progress.verification_progress.call_count, 3)
            self.assertFalse(verification_receipt(root, "version").exists())

    def test_in_place_write_and_replacement_still_fail_during_hashing(self):
        for replace in [False, True]:
            with self.subTest(replace=replace), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                data = root / "data"
                data.write_bytes(b"audio")
                progress = Mock()
                progress.should_stop.return_value = False

                def change(*args):
                    if replace:
                        other = root / "replacement"
                        other.write_bytes(b"audio")
                        other.replace(data)
                    else:
                        before = data.stat()
                        data.write_bytes(b"audio")
                        os.utime(data, ns=(before.st_atime_ns, before.st_mtime_ns + 1))

                progress.verification_progress.side_effect = change
                with self.assertRaisesRegex(ValueError, "changed during verification"):
                    verify_files(root, [{"path": "data", "sha256": hashlib.sha256(b"audio").hexdigest()}], "version", progress)
                self.assertFalse(verification_receipt(root, "version").exists())


class ModelPlacementTests(unittest.TestCase):
    def test_model_transfer_keeps_its_own_execution_identity(self):
        import io
        import tarfile
        from input_verification import prepare_model
        from progress import Progress
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cache, output = root / "cache", root / "output"
            cache.mkdir()
            with tarfile.open(cache / "model.tar", "w") as archive:
                entry = tarfile.TarInfo("asr/config.json")
                entry.size = 2
                archive.addfile(entry, io.BytesIO(b"{}"))
            source = {"status": "completed", "job_id": "source-training", "assignment_id": 10, "artifact_type": "asr", "artifact_relative_path": "asr", "elapsed_seconds": 999, "gpu_count": 2}
            job = {"job_id": "model-transfer", "assignment_id": 20, "node_name": "target", "output_root": str(output), "training_config": {"gpu_ids": [], "model_cache_root": str(cache), "workflow_model": source,
                   "model_artifact": {"archive_sha256": hashlib.sha256((cache / "model.tar").read_bytes()).hexdigest()}}}
            prepare_model(job, Progress(job))
            result = json.loads((output / "training-report.json").read_text())
            self.assertEqual(result["job_id"], "model-transfer")
            self.assertEqual(result["assignment_id"], 20)
            self.assertEqual(result["gpu_count"], 0)
            self.assertTrue(Path(result["model_path"]).is_dir())

    def test_model_archive_cannot_create_a_symlink(self):
        import tarfile
        from input_verification import prepare_model
        from progress import Progress
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            cache = root / "cache"
            cache.mkdir()
            with tarfile.open(cache / "model.tar", "w") as archive:
                entry = tarfile.TarInfo("asr/unsafe")
                entry.type = tarfile.SYMTYPE
                entry.linkname = "/outside"
                archive.addfile(entry)
            job = {"job_id": "transfer", "assignment_id": 1, "node_name": "target", "output_root": str(root / "output"), "training_config": {"gpu_ids": [], "model_cache_root": str(cache), "workflow_model": {"artifact_relative_path": "asr"}, "model_artifact": {"archive_sha256": hashlib.sha256((cache / "model.tar").read_bytes()).hexdigest()}}}
            with self.assertRaisesRegex(ValueError, "unsafe model archive"):
                prepare_model(job, Progress(job))


class DatasetSubsetTests(unittest.TestCase):
    def test_subset_is_versioned_without_changing_the_source(self):
        from dataset_subset import prepare
        from progress import Progress
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source, output = root / "source", root / "subset"
            source.mkdir()
            output.mkdir()
            files = []
            for split in ["train", "validation", "test"]:
                path = source / (split + ".jsonl")
                path.write_text("".join(json.dumps({"text": split + str(i)}) + "\n" for i in range(3)))
                files.append({"path": path.name, "size_bytes": path.stat().st_size, "sha256": hashlib.sha256(path.read_bytes()).hexdigest()})
            original = (source / "train.jsonl").read_bytes()
            marker = source / "dataset-version.json"
            marker.write_text(json.dumps({"format": "naim-text-dataset-v1", "version": "original", "quality": {"valid": True, "dataset_format": "json"}, "files": files}))
            reference = {"version": "original", "manifest_sha256": hashlib.sha256(marker.read_bytes()).hexdigest()}
            job = {"job_id": "subset", "assignment_id": 10, "node_name": "storage", "output_root": str(output), "training_config": {"gpu_ids": [], "dataset_recipe": {"version": "small", "max_rows_per_split": 1, "sources": [{"dataset_root": str(source), "dataset_artifact": reference}]}}}
            prepare(job, Progress(job))
            report = json.loads((output / "training-report.json").read_text())
            self.assertEqual(report["status"], "completed")
            self.assertEqual(report["gpu_count"], 0)
            self.assertEqual(report["dataset_artifact"]["version"], "small")
            self.assertEqual(len((output / "train.jsonl").read_text().splitlines()), 1)
            self.assertEqual((source / "train.jsonl").read_bytes(), original)


if __name__ == "__main__":
    unittest.main()

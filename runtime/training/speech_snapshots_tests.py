"""Check snapshot identity with file fixtures; no model execution."""
import json
from pathlib import Path
import tempfile
import unittest

from executor_sdk import checksum
from executors.speech import export_reader_snapshots
from artifact_identity import validate_identity


class SpeechSnapshotTests(unittest.TestCase):
    def test_preserved_candidates_bind_model_and_producer_without_changing_tensors(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            candidate = root / "reader.safetensors"
            candidate.write_bytes(b"reader file fixture")
            sha = checksum(candidate)
            candidates = [{"step": 20, "path": str(candidate), "sha256": sha}]
            versions = []
            for folder, model, job in [("first", "a" * 64, "job-a"),
                                       ("copy", "a" * 64, "job-a"),
                                       ("model", "b" * 64, "job-a"),
                                       ("producer", "a" * 64, "job-b")]:
                target = root / folder; target.mkdir()
                descriptor = export_reader_snapshots(target, candidates, model, job)
                validate_identity(descriptor)
                self.assertEqual(checksum(target / "snapshots/step-20/model.safetensors"), sha)
                self.assertEqual(json.loads((target / "snapshots/origin.json").read_text()),
                                 {"source_model_id": model, "source_job_id": job})
                versions.append(descriptor["sha256"])
            self.assertEqual(versions[0], versions[1])
            self.assertEqual(len(set(versions)), 3)
            self.assertEqual(checksum(candidate), sha)

    def test_changed_candidate_cannot_produce_a_snapshot_artifact(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            candidate = root / "reader.safetensors"
            candidate.write_bytes(b"reader file fixture")
            expected = checksum(candidate)
            candidate.write_bytes(b"changed file fixture")
            with self.assertRaisesRegex(ValueError, "changed before export"):
                export_reader_snapshots(root, [{"step": 20, "path": str(candidate), "sha256": expected}], "a" * 64, "job-a")


if __name__ == "__main__":
    unittest.main()

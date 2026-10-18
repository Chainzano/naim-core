"""Keep training origins in model bytes and attempt measurements on copies."""
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from artifact_contract import manifest_document
from executors.framework_support import model_output
from model_provenance import save_model_origin
import training_checkpoint_tests as fixtures


class ModelProvenanceTests(unittest.TestCase):
    def test_model_has_checked_origins_without_runtime_data_dependencies(self):
        with tempfile.TemporaryDirectory() as temporary:
            value = fixtures.TrainingCheckpointTests().value(Path(temporary).resolve())
            target = Path(value["output_root"]) / "model"
            target.mkdir()
            (target / "weights.bin").write_bytes(b"model-fixture")
            memory = SimpleNamespace(max_memory_allocated=lambda: 128)
            with patch.dict("sys.modules", {"torch": SimpleNamespace(cuda=memory)}):
                first = model_output(value, target, "fixture", "fixture-model-v1")
                memory.max_memory_allocated = lambda: 256
                second = model_output(value, target, "fixture", "fixture-model-v1")
            self.assertEqual(first["sha256"], second["sha256"])
            self.assertEqual(first["dependencies"], [])
            self.assertEqual(first["observations"]["torch_peak_allocated_bytes"], 128)
            self.assertEqual(second["observations"]["torch_peak_allocated_bytes"], 256)
            self.assertEqual(manifest_document(first), manifest_document(second))
            origin = json.loads((target / "naim-model-origin.json").read_text())
            self.assertEqual(origin["runtime_image"], value["resources"]["image"])
            self.assertEqual({entry["key"] for entry in origin["training_inputs"]}, {"model", "dataset"})
            self.assertTrue(any(entry["path"] == "naim-model-origin.json" for entry in first["files"]))
            value["parameters"]["seed"] += 1
            with patch.dict("sys.modules", {"torch": SimpleNamespace(cuda=memory)}):
                changed = model_output(value, target, "fixture", "fixture-model-v1")
            self.assertNotEqual(first["sha256"], changed["sha256"])

    def test_origin_cannot_change_a_source_model_or_assignment_root(self):
        with tempfile.TemporaryDirectory() as temporary:
            value = fixtures.TrainingCheckpointTests().value(Path(temporary).resolve())
            for path in [value["inputs"]["model"]["path"], value["output_root"]]:
                with self.assertRaisesRegex(ValueError, "inside its training assignment"):
                    save_model_origin(value, path, "fixture", "fixture-model-v1")
                self.assertFalse((Path(path) / "naim-model-origin.json").exists())


if __name__ == "__main__": unittest.main()

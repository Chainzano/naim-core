"""Check native table state delivery without training a model."""
import copy
import importlib.util
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from tabular_checkpoint import TabularCheckpoint
import training_checkpoint_tests as fixtures


class Snapshot:
    def __init__(self, step): self.step = step
    def num_boosted_rounds(self): return self.step
    def __getstate__(self): return {"handle": b"native-snapshot-fixture"}


class TabularCheckpointTests(unittest.TestCase):
    def test_round_snapshot_is_delivered_and_rejects_changed_context_or_bytes(self):
        with tempfile.TemporaryDirectory() as temporary:
            value = fixtures.TrainingCheckpointTests().value(Path(temporary).resolve())
            del value["inputs"]["model"]
            with patch.dict("sys.modules", {"xgboost": type("Runtime", (), {"__version__": "fixture"})}):
                recovery = TabularCheckpoint(value)
                for step in [2, 4, 6]: recovery.save(Snapshot(step))
                selected = recovery.output(Snapshot(6))
            self.assertEqual(selected["step"], 6)
            self.assertEqual(selected["recovery_mode"], "full_state")
            self.assertFalse((Path(value["output_root"]) / "checkpoint-2").exists())
            self.assertTrue((Path(value["output_root"]) / "checkpoint-4").exists())
            resumed = copy.deepcopy(value)
            resumed["output_root"] = str(Path(temporary) / "next")
            resumed["inputs"]["checkpoint"] = selected
            self.assertEqual(TabularCheckpoint(resumed).selected, Path(selected["path"]))
            changed = copy.deepcopy(resumed)
            changed["parameters"]["seed"] += 1
            with self.assertRaisesRegex(ValueError, "original parameters"): TabularCheckpoint(changed)
            (Path(selected["path"]) / "snapshot.ubj").write_bytes(b"damaged")
            with self.assertRaisesRegex(ValueError, "size changed|checksum mismatch"): TabularCheckpoint(resumed)

    def test_partial_save_has_no_complete_catalog(self):
        with tempfile.TemporaryDirectory() as temporary:
            value = fixtures.TrainingCheckpointTests().value(Path(temporary).resolve())
            recovery = TabularCheckpoint(value)
            bad = Snapshot(3)
            with patch.dict("sys.modules", {"xgboost": type("Runtime", (), {"__version__": "fixture"})}):
                with patch.object(bad, "__getstate__", return_value={"handle": b"bytes", "other": True}):
                    with self.assertRaisesRegex(ValueError, "additional Python state"): recovery.save(bad)
            self.assertFalse(recovery.catalog.exists())
            self.assertFalse((Path(value["output_root"]) / "checkpoint-3").exists())

    @unittest.skipUnless(importlib.util.find_spec("xgboost"), "XGBoost runtime is not installed")
    def test_native_snapshot_round_trip_without_model_computation(self):
        import xgboost as xgb
        booster = xgb.Booster(params={"num_feature": 2})
        state = booster.__getstate__()
        self.assertEqual(set(state), {"handle"})
        restored = xgb.Booster.__new__(xgb.Booster)
        restored.__setstate__({"handle": bytearray(state["handle"])})
        self.assertEqual(restored.num_boosted_rounds(), 0)
        self.assertEqual(json.loads(booster.save_config()), json.loads(restored.save_config()))


if __name__ == "__main__": unittest.main()

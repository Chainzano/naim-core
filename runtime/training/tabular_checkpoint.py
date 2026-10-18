"""XGBoost memory snapshots for the registered numeric-table training method."""
import json
from pathlib import Path
import shutil

from progress import atomic_json
from checkpoint_catalog import write_catalog
from training_checkpoint import MARKER, capture_checkpoint, checked_checkpoint, context

FORMAT = "xgboost-training-state-v2"
FRAMEWORK = "xgboost"


class TabularCheckpoint:
    def __init__(self, value):
        self.value = value
        self.root = Path(value["output_root"])
        self.catalog = self.root / "checkpoint-catalog.json"
        self.selected = checked_checkpoint(value, FRAMEWORK, FORMAT)

    def restore(self):
        if self.selected is None: return None
        import xgboost as xgb
        state = json.loads((self.selected / "snapshot.json").read_text())
        marker = json.loads((self.selected / MARKER).read_text())
        if state.get("version") != xgb.__version__ or state.get("step") != marker["step"]:
            raise ValueError("XGBoost recovery needs the saved runtime version and round count")
        # Use native memory serialization without executing a Python pickle.
        booster = xgb.Booster.__new__(xgb.Booster)
        booster.__setstate__({"handle": bytearray((self.selected / "snapshot.ubj").read_bytes())})
        if booster.num_boosted_rounds() != state["step"]:
            raise ValueError("XGBoost snapshot round count differs from its recovery marker")
        return booster

    def save(self, booster):
        import xgboost as xgb
        step = booster.num_boosted_rounds()
        if step < 1: return
        destination = self.root / ("checkpoint-" + str(step))
        if destination.exists():
            if not (destination / MARKER).is_file():
                raise ValueError("an incomplete XGBoost checkpoint already uses this round")
            return
        pending = self.root / (".checkpoint-" + str(step) + "-pending")
        pending.mkdir()
        state = booster.__getstate__()
        if set(state) != {"handle"}:
            raise ValueError("XGBoost snapshot has additional Python state; update the recovery provider")
        (pending / "snapshot.ubj").write_bytes(state["handle"])
        atomic_json(pending / "snapshot.json", {"version": xgb.__version__, "step": step})
        atomic_json(pending / MARKER, {"context": context(self.value, FRAMEWORK), "step": step,
                                      "mode": "full_state", "restores": ["trees", "training_configuration", "native_memory_state", "global_step"]})
        pending.rename(destination)
        write_catalog(self.value, {"schema_version": 2, "framework": FRAMEWORK,
            "format": FORMAT, "path": str(destination), "step": step})
        complete = sorted((p for p in self.root.glob("checkpoint-*") if p.is_dir() and
                           (p / MARKER).is_file()), key=lambda p: int(p.name.split("-")[-1]))
        for old in complete[:-2]: shutil.rmtree(old)

    def output(self, booster):
        self.save(booster)
        if not self.catalog.is_file(): return None
        saved = json.loads(self.catalog.read_text())
        return capture_checkpoint(self.value, saved["path"], FRAMEWORK, FORMAT, saved["step"],
            ["trees", "training_configuration", "native_memory_state", "global_step"])

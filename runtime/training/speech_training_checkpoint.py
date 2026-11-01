"""Preserve speech selection, vocabulary and candidates with native Trainer state."""
import errno
import json
import os
from pathlib import Path
import shutil

from artifact_transfer import safe_relative
from progress import atomic_json
from reader_candidates import copy_candidate
from training_checkpoint import TrainerCheckpoint

FORMAT = "gemma-audio-trainer-state-v2"
STATE = "naim-speech-state"


def recovery_callback(interval=1000):
    """Save bounded native recovery state independently of candidate selection."""
    from transformers import TrainerCallback
    if (isinstance(interval, bool) or not isinstance(interval, (int, float))
            or not interval >= 1 or interval % 1 != 0):
        raise ValueError("recovery checkpoint interval must be a positive integer")
    interval = int(interval)

    class RecoveryCallback(TrainerCallback):
        def on_step_end(self, args, state, control, **kwargs):
            if state.global_step > 0 and state.global_step % interval == 0:
                control.should_save = True
            return control

    return RecoveryCallback()


class SpeechTrainingCheckpoint(TrainerCheckpoint):
    def __init__(self, value):
        self.native = Path(value["output_root"]) / "native"
        super().__init__(value, "transformers-gemma-audio", FORMAT)
        if self.resume_path:
            import torch.distributed as distributed
            if distributed.is_initialized() and distributed.get_rank() != 0:
                source = Path(self.resume_path)
                distributed.barrier()
                step = json.loads((source / "trainer_state.json").read_text())["global_step"]
                self.resume_path = str(self.native / ("checkpoint-" + str(step)))
                return
            self.resume_path = self.restore(Path(self.resume_path))
            self.mark(self.resume_path)
            if distributed.is_initialized():
                distributed.barrier()

    def mark(self, path, scaler_required=False):
        root = Path(path).resolve(strict=True)
        if not root.is_relative_to(self.native.resolve()):
            raise ValueError("speech checkpoints must stay inside their native assignment")
        extra = root / STATE
        pending = root / (STATE + ".partial")
        if pending.exists(): shutil.rmtree(pending)
        pending.mkdir()
        # The original reader files are needed for vocabulary and baseline fallback.
        # The source encoder remains a checked dependency; do not copy it here.
        vocabulary = pending / "asr"
        vocabulary.mkdir()
        for source in (self.native / "asr").iterdir():
            if source.is_file(): shutil.copyfile(source, vocabulary / source.name)
        selection = self.native / "model-selection.json"
        if selection.is_file(): shutil.copyfile(selection, pending / selection.name)
        candidates = self.native / "reader-candidates"
        if candidates.is_dir():
            shutil.copytree(candidates, pending / "reader-candidates", copy_function=copy_candidate)
            for record in (pending / "reader-candidates").glob("step-*/candidate.json"):
                row = json.loads(record.read_text())
                row["path"] = "reader-candidates/" + record.parent.name + "/model.safetensors"
                atomic_json(record, row)
        state = json.loads((root / "trainer_state.json").read_text())
        best = state.get("best_model_checkpoint")
        best_reference, best_step = None, None
        if best:
            best = Path(best).resolve(strict=True)
            if not best.is_relative_to(self.native.resolve()):
                raise ValueError("the selected speech checkpoint is outside its assignment")
            try: best_step = int(best.name.removeprefix("checkpoint-"))
            except ValueError as error: raise ValueError("the selected speech checkpoint has no native step") from error
            if best_step < 1: raise ValueError("the selected speech checkpoint has no completed step")
            if best == root:
                best_reference = "self"
            else:
                # Best-model loading needs weights; optimizer state belongs to root.
                shutil.copytree(best, pending / "best", ignore=shutil.ignore_patterns(
                    STATE, STATE + ".partial", "optimizer.pt", "scheduler.pt",
                    "rng_state*.pth", "scaler.pt", "trainer_state.json"))
                best_reference = "best"
        atomic_json(pending / "state.json", {"schema_version": 1, "best_checkpoint": best_reference, "best_step": best_step})
        if extra.exists(): shutil.rmtree(extra)
        pending.replace(extra)
        super().mark(root, scaler_required)

    def restore(self, source):
        extra = source / STATE
        state = json.loads((extra / "state.json").read_text())
        if state.get("schema_version") != 1 or state.get("best_checkpoint") not in {None, "self", "best"}:
            raise ValueError("speech checkpoint has no supported selection state")
        self.native.mkdir(parents=True, exist_ok=True)
        saved_trainer_state = json.loads((source / "trainer_state.json").read_text())
        working = self.native / ("checkpoint-" + str(saved_trainer_state["global_step"]))
        # The copied state JSON is rebased below. Native weights are read only.
        def copy_file(src, dst):
            if Path(src).name == "trainer_state.json": return shutil.copyfile(src, dst)
            try: os.link(src, dst)
            except OSError as error:
                if error.errno != errno.EXDEV: raise
                shutil.copyfile(src, dst)
            return dst
        shutil.copytree(source, working, copy_function=copy_file)
        shutil.copytree(extra / "asr", self.native / "asr")
        selection = extra / "model-selection.json"
        if selection.is_file(): shutil.copyfile(selection, self.native / selection.name)
        candidates = extra / "reader-candidates"
        if candidates.is_dir():
            shutil.copytree(candidates, self.native / "reader-candidates", copy_function=copy_candidate)
            for record in (self.native / "reader-candidates").glob("step-*/candidate.json"):
                row = json.loads(record.read_text())
                selected = self.native / safe_relative(row["path"])
                if selected != record.parent / "model.safetensors":
                    raise ValueError("speech candidate path differs from its saved step")
                row["path"] = str(selected)
                atomic_json(record, row)
        best = None
        if state["best_checkpoint"]:
            step = state.get("best_step")
            if not isinstance(step, int) or isinstance(step, bool) or step < 1:
                raise ValueError("speech selection has no completed best-model step")
            best = self.native / ("checkpoint-" + str(step))
            if state["best_checkpoint"] == "best":
                if best == working: raise ValueError("speech best-model step differs from its saved weights")
                shutil.copytree(extra / "best", best, copy_function=copy_file)
            elif best != working:
                raise ValueError("speech selection differs from its latest native checkpoint")
        native_state = json.loads((working / "trainer_state.json").read_text())
        native_state["best_model_checkpoint"] = str(best) if best else None
        atomic_json(working / "trainer_state.json", native_state)
        return str(working)

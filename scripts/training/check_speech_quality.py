"""Run offline reader recovery checks with PYTHONPATH set to runtime/training."""
import copy
import os
from pathlib import Path
import tempfile

import torch
from transformers import Trainer, TrainerCallback, set_seed

from audio_ctc import build_training_arguments, initialize_selection, train_reader
from progress import Progress
from reader_candidates import save_candidate, saved_candidates
from speech_training_checkpoint import (
    SELECTION, SpeechTrainingCheckpoint, load_baseline, read_selection,
    recovery_callback, save_baseline,
)
from training_checkpoint import save_before_rotation
from training_checkpoint_tests import TrainingCheckpointTests

DEVICE = torch.device("cpu" if os.environ.get("TEST_CPU") == "1" else "cuda:0")
MAX_STEPS = 34


class TinyReader(torch.nn.Module):
    def __init__(self):
        super().__init__()
        self.encoder = torch.nn.Linear(2, 2).requires_grad_(False)
        self.reader = torch.nn.Linear(2, 1)
        self.dropout = torch.nn.Dropout(0.25)

    def forward(self, input_ids, labels):
        logits = self.reader(self.dropout(self.encoder(input_ids.float())))
        return {"loss": (logits - labels).square().mean(), "logits": logits}


class EndAtTen(TrainerCallback):
    def on_step_end(self, args, state, control, **kwargs):
        if state.global_step == 10:
            control.should_training_stop = True
        return control


def run(settings, *, interrupted=False, initial=False, rotation=False):
    set_seed(42)
    recovery = SpeechTrainingCheckpoint(settings)
    root = recovery.native
    if not recovery.resume_path:
        (root / "asr").mkdir(parents=True)
        (root / "asr" / "words.json").write_text("[]")
    config = settings["parameters"]
    model = TinyReader()
    progress = Progress({"job_id": "recovery-probe", "output_root": settings["output_root"]})

    class ProbeTrainer(Trainer):
        def _save_checkpoint(self, model_arg, trial):
            def complete():
                step = self.state.global_step
                if rotation:
                    save_candidate(model_arg, root, step)
                recovery.mark(root / f"checkpoint-{step}")
            native_save = super()._save_checkpoint
            save_before_rotation(self, lambda: native_save(model_arg, trial), complete)

    rows = [{"input_ids": [index % 3, 1], "labels": [float(index % 5)]} for index in range(72)]
    args = build_training_arguments(config, root, DEVICE, has_validation=True)
    args.disable_tqdm = True
    args.dataloader_pin_memory = DEVICE.type == "cuda"
    callbacks = [recovery_callback(10)]
    if interrupted:
        callbacks.append(EndAtTen())
    trainer = ProbeTrainer(model=model, args=args, train_dataset=rows, eval_dataset=rows[:2],
                           compute_metrics=lambda prediction: {"wer": 0.25}, callbacks=callbacks)

    if rotation and initial:
        save_candidate(model, root, 0)
    if not rotation:
        if recovery.resume_path:
            selection = read_selection(root, config, strict_baseline=True, needs_baseline=True)
        else:
            selection = {"policy": "strict", "baseline_weights_sha256": save_baseline(model, root)}
            constraints = dict(config["selection_constraints"])
            initialize_selection(trainer, config, selection, constraints, progress, selection_path=root / SELECTION)
    train_reader(trainer, {**config, "resume_from_checkpoint": recovery.resume_path}, progress)
    checkpoint = recovery.output(trainer)
    step = trainer.state.global_step
    optimizer = torch.load(Path(checkpoint["path"]) / "optimizer.pt", map_location="cpu", weights_only=True)
    assert checkpoint["step"] == step
    assert {int(value["step"]) for value in optimizer["state"].values()} == {step}
    assert len(list(root.glob("checkpoint-*"))) <= 2
    params = {name: tensor.detach().cpu().clone() for name, tensor in model.state_dict().items()}
    if not rotation:
        load_baseline(model, root)
        assert any(not torch.equal(params[name], tensor.cpu()) for name, tensor in model.state_dict().items())
    steps = [entry["step"] for entry in saved_candidates(root)]
    return step, checkpoint, params, steps if rotation else selection


def main():
    if DEVICE.type == "cuda":
        assert torch.cuda.is_available()
    torch.set_num_threads(1)
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        settings = TrainingCheckpointTests().value(root)
        settings["parameters"].update(max_steps=MAX_STEPS, save_steps=100,
            gradient_accumulation_steps=1, selection_baseline_constraints=["eval_wer"],
            selection_constraints={"eval_cer": 0.4})
        step, _, full, baseline = run(settings)
        assert step == MAX_STEPS
        stop = {**settings, "output_root": str(root / "interrupted")}
        resume_step, checkpoint, _, interrupted_baseline = run(stop, interrupted=True)
        assert resume_step == 10
        resumed = copy.deepcopy(settings)
        resumed["inputs"]["checkpoint"] = checkpoint
        resumed["output_root"] = str(root / "resumed")
        step, _, recovered, resumed_baseline = run(resumed)
        assert step == MAX_STEPS
        assert baseline["baseline_metrics"]["eval_wer"] == 0.25
        assert baseline["constraints"] == {"eval_wer": 0.25, "eval_cer": 0.4}
        assert baseline["selected_step"] == interrupted_baseline["selected_step"] == resumed_baseline["selected_step"] == 0
        assert interrupted_baseline["baseline_metrics"] == resumed_baseline["baseline_metrics"]
        assert resumed_baseline["constraints"] == baseline["constraints"]
        assert all(torch.equal(value, recovered[key]) for key, value in full.items())
        settings["parameters"].update(checkpoint_selection="post_calibration", save_steps=1)
        for initial in (False, True):
            rotation = {**settings, "output_root": str(root / f"rotation-{initial}")}
            step, _, _, steps = run(rotation, rotation=True, initial=initial)
            expected = ([0] if initial else []) + list(range(5 if initial else 4, MAX_STEPS + 1))
            assert step == MAX_STEPS and steps == expected
        print(f"PASS {DEVICE}: exact weights at step {MAX_STEPS} after resume from step 10, "
              "baseline and constraints retained, optimizer complete, retention rotated with and without step 0")


if __name__ == "__main__":
    main()

"""Check portable speech recovery files without loading model weights."""
import copy
import errno
import json
from pathlib import Path
import shutil
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import patch

from executor_sdk import artifact, checksum
from speech_training_checkpoint import (
    BASELINE_WEIGHTS, FORMAT, SELECTION, STATE, SpeechTrainingCheckpoint,
    load_baseline, read_selection, recovery_callback, save_baseline,
)
from reader_candidates import copy_candidate
from training_checkpoint_tests import native_files
import training_checkpoint_tests as fixtures


class SpeechTrainingCheckpointTests(unittest.TestCase):
    def test_recovery_cadence_saves_complete_bounded_native_state_and_resumes_optimizer(self):
        import torch
        from transformers import Trainer, TrainerCallback, TrainingArguments
        from training_checkpoint import trainer_state

        torch.set_num_threads(1)
        class Model(torch.nn.Module):
            def __init__(self):
                super().__init__()
                self.weight = torch.nn.Parameter(torch.tensor(1.0))
            def forward(self, x, labels):
                return {"loss": (self.weight * x - labels).square().mean()}
        class StopAtThree(TrainerCallback):
            def on_step_end(self, args, state, control, **kwargs):
                if state.global_step == 3:
                    control.should_training_stop = True
                return control
        with tempfile.TemporaryDirectory() as directory:
            args = TrainingArguments(output_dir=directory, use_cpu=True, max_steps=4,
                save_steps=100000, save_total_limit=2, per_device_train_batch_size=1,
                report_to=[], disable_tqdm=True)
            dataset = [{"x": [1.0], "labels": [0.0]}] * 8
            trainer = Trainer(model=Model(), args=args, train_dataset=dataset,
                              callbacks=[recovery_callback(1), StopAtThree()])
            trainer.train()
            saved = sorted(path.name for path in Path(directory).glob("checkpoint-*"))
            self.assertEqual(saved, ["checkpoint-2", "checkpoint-3"])
            checkpoint = Path(directory) / "checkpoint-3"
            self.assertEqual(trainer_state(checkpoint), 3)
            resumed = Trainer(model=Model(), args=args, train_dataset=dataset,
                              callbacks=[recovery_callback(1)])
            resumed.train(resume_from_checkpoint=str(checkpoint))
            state = torch.load(Path(directory) / "checkpoint-4/optimizer.pt", weights_only=True)
            self.assertTrue(state["state"])
            self.assertTrue(all(int(value["step"]) == 4 for value in state["state"].values()))
            self.assertEqual(resumed.state.global_step, 4)
            self.assertEqual(len(list(Path(directory).glob("checkpoint-*"))), 2)

    def test_recovery_interval_requires_positive_whole_updates(self):
        for value in [True, 0, -1, .5, float("inf"), float("nan"), "1000"]:
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "positive integer"):
                recovery_callback(value)

    def test_candidate_links_survive_atomic_replacement_and_keep_metadata_separate(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            source = root / "source"; source.mkdir()
            weights = source / "model.safetensors"; weights.write_bytes(b"saved-candidate")
            metadata = source / "candidate.json"; metadata.write_text('{"path":"original"}')
            copied = root / "snapshot"
            shutil.copytree(source, copied, copy_function=copy_candidate)
            self.assertEqual(weights.stat().st_ino, (copied / weights.name).stat().st_ino)
            (copied / metadata.name).write_text('{"path":"snapshot"}')
            self.assertEqual(metadata.read_text(), '{"path":"original"}')
            pending = source / "model.safetensors.partial"; pending.write_bytes(b"new-candidate")
            pending.replace(weights)
            self.assertEqual((copied / weights.name).read_bytes(), b"saved-candidate")
            with patch("reader_candidates.os.link", side_effect=OSError(errno.EXDEV, "different disk")):
                copy_candidate(weights, root / "cross-device.safetensors")
            self.assertEqual((root / "cross-device.safetensors").read_bytes(), b"new-candidate")
            with patch("reader_candidates.os.link", side_effect=OSError(errno.ENOSPC, "full")):
                with self.assertRaises(OSError): copy_candidate(weights, root / "full.safetensors")

    def test_resume_retains_selection_candidates_and_rebases_best_model(self):
        for best_is_latest in [False, True]:
            with self.subTest(best_is_latest=best_is_latest), tempfile.TemporaryDirectory() as temp:
                root = Path(temp).resolve()
                value = fixtures.TrainingCheckpointTests().value(root)
                value["parameters"]["selection_baseline_constraints"] = ["eval_wer"]
                native = Path(value["output_root"]) / "native"
                asr = native / "asr"; asr.mkdir(parents=True)
                (asr / "words.json").write_text('["<unk>", "hello"]')
                (asr / "reader.safetensors").write_bytes(b"baseline-reader")
                (native / BASELINE_WEIGHTS).write_bytes(b"original-initialized-state")
                (asr / "prototypes.safetensors").write_bytes(b"vocabulary-vectors")
                selection = {"policy": "strict", "constraints": {"eval_wer": .2},
                             "baseline_metrics": {"eval_wer": .2}, "objective_best": .19,
                             "checks_without_improvement": 2, "selected_step": 3 if best_is_latest else 1,
                             "baseline_weights_sha256": checksum(native / BASELINE_WEIGHTS)}
                (native / SELECTION).write_text(json.dumps(selection))
                candidate = native / "reader-candidates/step-1"
                candidate.mkdir(parents=True)
                (candidate / "model.safetensors").write_bytes(b"candidate-reader")
                (candidate / "candidate.json").write_text(json.dumps({"step": 1,
                    "path": str(candidate / "model.safetensors"),
                    "sha256": checksum(candidate / "model.safetensors"), "resumable": False}))
                first = native / "checkpoint-1"; native_files(first, 1)
                latest = native / "checkpoint-3"; native_files(latest, 3)
                best = latest if best_is_latest else first
                saved_state = {"global_step": 3, "epoch": .5, "max_steps": 10,
                               "best_model_checkpoint": str(best), "best_metric": .19}
                (latest / "trainer_state.json").write_text(json.dumps(saved_state))
                recovery = SpeechTrainingCheckpoint(value)
                recovery.mark(latest)
                trainer = SimpleNamespace(state=SimpleNamespace(global_step=3))
                selected = recovery.output(trainer)
                self.assertEqual(selected["format"], FORMAT)
                canonical = root / "canonical"; shutil.copytree(latest, canonical)
                canonical_hash = checksum(canonical / "trainer_state.json")
                selected["path"] = str(canonical)
                shutil.rmtree(Path(value["output_root"]))
                resumed_value = copy.deepcopy(value)
                resumed_value["output_root"] = str(root / "next")
                resumed_value["inputs"]["checkpoint"] = selected
                restored = SpeechTrainingCheckpoint(resumed_value)
                working = Path(restored.resume_path)
                state = json.loads((working / "trainer_state.json").read_text())
                self.assertTrue(Path(state["best_model_checkpoint"]).is_relative_to(restored.native))
                self.assertEqual(Path(state["best_model_checkpoint"]).name, "checkpoint-3" if best_is_latest else "checkpoint-1")
                self.assertTrue((Path(state["best_model_checkpoint"]) / "model.safetensors").is_file())
                self.assertEqual(state["global_step"], 3)
                self.assertEqual(state["epoch"], .5)
                self.assertEqual(json.loads((restored.native / "model-selection.json").read_text()), selection)
                row = json.loads((restored.native / "reader-candidates/step-1/candidate.json").read_text())
                self.assertEqual(Path(row["path"]), restored.native / "reader-candidates/step-1/model.safetensors")
                self.assertEqual(checksum(row["path"]), row["sha256"])
                self.assertEqual((restored.native / "asr/reader.safetensors").read_bytes(), b"baseline-reader")
                self.assertEqual((restored.native / BASELINE_WEIGHTS).read_bytes(), b"original-initialized-state")
                self.assertEqual(checksum(canonical / "trainer_state.json"), canonical_hash)
                self.assertEqual(artifact("checkpoint", canonical, format=FORMAT, dependencies=selected["dependencies"])["sha256"], selected["sha256"])

                invalid_value = {**value, "output_root": str(root / "invalid")}
                invalid = SpeechTrainingCheckpoint(invalid_value)
                (canonical / STATE / SELECTION).unlink()
                with self.assertRaisesRegex(ValueError, "missing its original selection state"):
                    invalid.restore(canonical)
                self.assertFalse(invalid.native.exists())


    def test_strict_resume_checks_baseline_constraints_and_exact_fallback_tensors(self):
        import torch
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            model = torch.nn.Module()
            model.encoder = torch.nn.Sequential(torch.nn.Linear(2, 2), torch.nn.Linear(2, 2))
            model.encoder[0].requires_grad_(False)
            model.reader = torch.nn.Linear(2, 1)
            model.register_buffer("prototypes", torch.ones(3))
            original = {key: value.clone() for key, value in model.state_dict().items()}
            config = {"selection_baseline_constraints": ["eval_cer"]}
            selection = {"policy": "strict", "selected_step": 0, "constraints": {"eval_cer": .09},
                         "baseline_metrics": {"eval_wer": .25, "eval_cer": .09}, "objective_best": .25,
                         "baseline_weights_sha256": save_baseline(model, root)}
            (root / SELECTION).write_text(json.dumps(selection))
            def load_selection():
                return read_selection(root, config, strict_baseline=True, needs_baseline=True)
            self.assertEqual(load_selection(), selection)
            with torch.no_grad():
                model.encoder[1].weight.add_(1)
                model.reader.weight.add_(1)
                model.prototypes.zero_()
            load_baseline(model, root)
            for name, value in model.state_dict().items():
                self.assertTrue(torch.equal(value, original[name]), name)
            for updates, error in [
                ({"baseline_metrics": {}}, "finite original baseline"),
                ({"baseline_metrics": {"eval_wer": float("inf"), "eval_cer": .09}}, "finite original baseline"),
                ({"constraints": {"eval_cer": .20}}, "constraints differ"),
                ({"objective_best": .26}, "invalid selection objective"),
            ]:
                (root / SELECTION).write_text(json.dumps({**selection, **updates}))
                with self.assertRaisesRegex(ValueError, error):
                    load_selection()
            (root / SELECTION).write_text(json.dumps(selection))
            (root / BASELINE_WEIGHTS).write_bytes(b"changed")
            with self.assertRaisesRegex(ValueError, "checked original baseline weights"):
                load_selection()
            (root / SELECTION).unlink()
            with self.assertRaisesRegex(ValueError, "missing its original selection state"):
                load_selection()


if __name__ == "__main__": unittest.main()

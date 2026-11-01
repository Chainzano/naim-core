"""Check shared CTC gradients and native save/stop/resume on two CPU ranks."""
import copy
import json
import os
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest
from unittest.mock import patch

from distributed_execution import launch, process_group


def worker():
    import torch
    import torch.distributed as distributed
    from transformers import Trainer, TrainerCallback, TrainingArguments
    from audio_ctc import CTCReader
    from audio_ctc_tests import Encoder
    from executor_sdk import emit
    from executors.framework_support import FrameworkProgress
    from progress import atomic_json, trainer_callback
    from training_checkpoint import TrainerCheckpoint, save_before_rotation, trainer_state
    from speech_training_checkpoint import recovery_callback

    torch.set_num_threads(1)
    root = Path(os.environ["NAIM_DISTRIBUTED_TEST_ROOT"])
    rank = int(os.environ["RANK"])
    os.environ.update(NAIM_EXECUTOR_OUTPUT=str(root), NAIM_TRAINING_JOB_ID="cpu-ddp",
                      NAIM_EXECUTOR_ASSIGNMENT="1")
    with process_group(torch.device("cpu")):
        emit("metrics", owner_rank=rank)
        torch.manual_seed(42)
        encoder = Encoder().requires_grad_(False)
        vocabulary = SimpleNamespace(decoder="subword", size=4, root=root)
        model = CTCReader(encoder, vocabulary, {"reader_hidden_size": 16, "reader_layers": 1,
                          "reader_attention_heads": 4, "reader_dropout": 0, "reader_position_kernel": 3})
        reference = copy.deepcopy(model)
        frozen = {name: item.clone() for name, item in encoder.state_dict().items()}
        wrapped = torch.nn.parallel.DistributedDataParallel(model, broadcast_buffers=False)
        torch.manual_seed(100)
        inputs = {"input_features": torch.randn(2, 16, 8),
                  "input_features_mask": torch.ones(2, 16, dtype=torch.bool),
                  "labels": torch.tensor([[2, 3], [3, 2]])}
        expected = torch.optim.SGD(reference.parameters(), lr=.01)
        actual = torch.optim.SGD(wrapped.parameters(), lr=.01)
        reference(**inputs)["loss"].backward(); expected.step()
        wrapped(**{key: item[rank:rank + 1] for key, item in inputs.items()})["loss"].backward()
        actual.step()
        for name, item in model.state_dict().items():
            torch.testing.assert_close(item, reference.state_dict()[name], rtol=1e-5, atol=1e-6)
        if any(not torch.equal(frozen[name], item) for name, item in encoder.state_dict().items()):
            raise AssertionError("distributed CTC training changed the frozen encoder")

        class TinyModel(torch.nn.Module):
            def __init__(self):
                super().__init__(); self.linear = torch.nn.Linear(1, 1)
            def forward(self, x, labels):
                return {"loss": (self.linear(x) - labels).square().mean()}

        class StopAt(TrainerCallback):
            def __init__(self, directory, assignment, step):
                self.directory, self.assignment, self.step = directory, assignment, step
            def on_step_end(self, args, state, control, **kwargs):
                if rank == 0 and state.global_step == self.step:
                    atomic_json(self.directory / "control.json", {"action": "stop",
                                "assignment_id": self.assignment, "reason": "operator_stop"})

        value = {"job_id": "cpu-ddp", "assignment_id": 1, "operation": "train",
                 "output_root": str(root / "first"), "parameters": {}, "inputs": {},
                 "resources": {"gpu_ids": ["test-a", "test-b"],
                               "image": "example.invalid/test@sha256:" + "a" * 64}}
        dataset = [{"x": [float(i)], "labels": [float(i * 2)]} for i in range(8)]
        selected = None
        for step in [2, 3]:
            current = copy.deepcopy(value)
            current["output_root"] = str(root / ("first" if step == 2 else "resumed"))
            current["assignment_id"] = step
            if selected is not None: current["inputs"]["checkpoint"] = selected
            recovery = TrainerCheckpoint(current, "test-transformers")
            progress = FrameworkProgress(current)
            class CheckedTrainer(Trainer):
                def _save_checkpoint(self, model, trial):
                    native_save = super()._save_checkpoint
                    save_before_rotation(self, lambda: native_save(model, trial),
                        lambda: recovery.mark(Path(self.args.output_dir) / ("checkpoint-" + str(self.state.global_step))))
            directory = Path(current["output_root"])
            os.environ.update(NAIM_EXECUTOR_OUTPUT=str(directory), NAIM_EXECUTOR_ASSIGNMENT=str(step))
            trainer = CheckedTrainer(model=TinyModel(),
                args=TrainingArguments(output_dir=str(directory), max_steps=100,
                    use_cpu=True, ddp_backend="gloo", per_device_train_batch_size=1,
                    save_steps=50, save_total_limit=2, report_to=[], disable_tqdm=True,
                    ddp_find_unused_parameters=False, ddp_broadcast_buffers=False),
                train_dataset=dataset,
                callbacks=[StopAt(directory, step, step), trainer_callback(progress), recovery_callback(1)])
            trainer.train(resume_from_checkpoint=recovery.resume_path)
            if trainer.state.global_step != step:
                raise AssertionError("distributed stop or native resume lost completed optimizer steps")
            checkpoint = directory / ("checkpoint-" + str(step))
            if trainer_state(checkpoint, 2) != step:
                raise AssertionError("the complete checkpoint has no state from both ranks")
            optimizer = torch.load(checkpoint / "optimizer.pt", map_location="cpu", weights_only=True)
            if not optimizer["state"] or any(int(item["step"]) != step for item in optimizer["state"].values()):
                raise AssertionError("native resume reset the optimizer state")
            gathered = [torch.empty_like(trainer.model.linear.weight) for _ in range(2)]
            distributed.all_gather(gathered, trainer.model.linear.weight.detach())
            torch.testing.assert_close(gathered[0], gathered[1], rtol=0, atol=0)
            if rank == 0:
                selected = recovery.output(trainer)
                atomic_json(root / "selected.json", selected)
            distributed.barrier()
            selected = json.loads((root / "selected.json").read_text())
        atomic_json(root / ("rank-" + str(rank) + ".json"), {"step": step, "shared_weights": True})


class DistributedExecutionTests(unittest.TestCase):
    def test_worker_error_reaches_launcher_without_collective_shutdown(self):
        import torch.distributed as distributed
        with patch.dict(os.environ, {"WORLD_SIZE": "2"}), \
                patch.object(distributed, "is_initialized", return_value=False), \
                patch.object(distributed, "init_process_group"), \
                patch.object(distributed, "barrier") as barrier, \
                patch.object(distributed, "destroy_process_group", side_effect=AssertionError("collective shutdown")) as destroy:
            with self.assertRaisesRegex(ValueError, "worker failure"):
                with process_group(SimpleNamespace(type="cpu")):
                    raise ValueError("worker failure")
            barrier.assert_not_called()
            destroy.assert_not_called()

    def test_workers_can_enter_the_same_prepared_output(self):
        from executors.speech import execute
        with tempfile.TemporaryDirectory() as directory:
            value = {"operation": "train", "inputs": {"dataset": {}, "model": {}}}
            job = {"output_root": str(Path(directory) / "native"),
                   "method": "ctc_head", "training_config": {}}
            with patch("executors.speech.FrameworkProgress", return_value=SimpleNamespace(rank=1)), \
                    patch("speech_training_checkpoint.SpeechTrainingCheckpoint", return_value=SimpleNamespace(resume_path=None)), \
                    patch("audio_ctc.train") as train:
                execute(value, job)
                execute(value, job)
            self.assertEqual(train.call_count, 2)

    def test_shared_gradients_cooperative_stop_and_complete_native_resume(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            with patch.dict(os.environ, {"NAIM_DISTRIBUTED_TEST_ROOT": str(root),
                                         "OMP_NUM_THREADS": "1", "CUDA_VISIBLE_DEVICES": ""}):
                launch("distributed_execution_tests", 2)
            for rank in range(2):
                self.assertEqual(json.loads((root / ("rank-" + str(rank) + ".json")).read_text()),
                                 {"step": 3, "shared_weights": True})
            lines = [json.loads(line) for line in (root / "metrics.jsonl").read_text().splitlines()]
            self.assertEqual(lines, [{"job_id": "cpu-ddp", "attempt": 1,
                                     "ts": lines[0]["ts"], "owner_rank": 0}])
            for name, step in [("first", 2), ("resumed", 3)]:
                checkpoint = root / name / ("checkpoint-" + str(step))
                self.assertTrue(all((checkpoint / ("rng_state_" + str(rank) + ".pth")).is_file()
                                    for rank in range(2)))


if __name__ == "__main__":
    if int(os.environ.get("WORLD_SIZE", "1")) > 1:
        worker()
    else:
        unittest.main()

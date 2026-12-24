#!/usr/bin/env python3
import importlib.util
import json
import os
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch
from types import SimpleNamespace


def load_runner():
    runner_path = Path(__file__).with_name("runner.py")
    spec = importlib.util.spec_from_file_location("naim_training_runner", runner_path)
    module = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(module)
    return module


def write_json(path: Path, payload: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(payload), encoding="utf-8")


def test_dry_run_contract(runner) -> None:
    with tempfile.TemporaryDirectory(prefix="naim-training-runner-dry-") as temp:
        root = Path(temp)
        output_root = root / "out"
        job = {
            "job_id": "runner-dry",
            "base_model_path": str(root / "model"),
            "dataset_source": str(root / "train.jsonl"),
            "output_root": str(output_root),
            "adapter_artifact_path": str(output_root / "adapter"),
            "training_config": {"dry_run": True},
        }
        write_json(root / "job.json", job)
        loaded = runner.load_job(root / "job.json")
        assert runner.is_dry_run(loaded)
        runner.run_dry_job(loaded)
        assert (output_root / "dry-run.json").exists()
        assert not (output_root / "adapter" / "adapter_config.json").exists()
        assert (output_root / "metrics.jsonl").exists()
        assert (output_root / "logs.jsonl").exists()
        report = json.loads((output_root / "training-report.json").read_text(encoding="utf-8"))
        assert report["status"] == "completed"
        assert report["dry_run"] is True


def test_rocm_assignment(runner) -> None:
    config = {"gpu_ids": ["3"]}
    job = {"training_gpu_backend": "rocm", "training_config": config}
    for hip_version, available, count, error in [
        ("7.1", True, 1, None),
        (None, True, 1, "require the ROCm training runtime"),
        ("7.1", False, 0, "require the ROCm training runtime"),
        ("7.1", True, 2, "differs from the training assignment"),
    ]:
        torch = SimpleNamespace(
            version=SimpleNamespace(hip=hip_version),
            cuda=SimpleNamespace(is_available=lambda: available, device_count=lambda: count),
        )
        with patch.dict(sys.modules, {"torch": torch}):
            try:
                runner.verify_rocm_assignment(job)
            except ValueError as exception:
                assert error and error in str(exception)
            else:
                assert not error
    with patch.dict(sys.modules, {"torch": None}):
        runner.verify_rocm_assignment({"training_config": config})


def test_download_progress_contract() -> None:
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-download-progress-") as temp:
        progress = Progress({"job_id": "download", "output_root": temp})
        bar_type = progress.download_progress(phase="downloading", file="source.parquet")
        with patch("progress.time.monotonic", return_value=progress.started + 1):
            bar = bar_type(total=100, initial=20, disable=True)
            bar.update(10)
        with patch("progress.time.monotonic", return_value=progress.started + 4):
            bar.update(30)
            bar.close()
        rows = [json.loads(line) for line in (Path(temp) / "metrics.jsonl").read_text().splitlines()]
        assert [row["download_bytes"] for row in rows] == [20, 60]
        assert abs(rows[-1]["download_bytes_per_second"] - 40 / 3) < 1e-9
        with patch("progress.time.monotonic", return_value=progress.started + 86400):
            bar._report()
            assert not progress.should_stop()
        assert len((Path(temp) / "metrics.jsonl").read_text().splitlines()) == 2, "idle heartbeats must not count as downloaded bytes"
        assert all(row["download_total_bytes"] == 100 for row in rows)
        assert all(row["phase"] == "downloading" and row["file"] == "source.parquet" for row in rows)
        # Closing a partial transfer must report its actual count, never the total.
        with bar_type(total=100, disable=True) as bar:
            bar.update(7)
        rows = [json.loads(line) for line in (Path(temp) / "metrics.jsonl").read_text().splitlines()]
        assert rows[-1]["download_bytes"] == 7


def test_step_progress_without_loss_log() -> None:
    from progress import Progress, trainer_callback
    with tempfile.TemporaryDirectory(prefix="naim-step-progress-") as temp:
        progress = Progress({"job_id": "steps", "output_root": temp})
        callback = trainer_callback(progress)
        state = SimpleNamespace(global_step=5, max_steps=10)
        control = SimpleNamespace()
        with patch("progress.time.monotonic", return_value=progress.started + 1):
            callback.on_step_end(SimpleNamespace(), state, control)
            state.global_step = 6
            callback.on_step_end(SimpleNamespace(), state, control)
        with patch("progress.time.monotonic", return_value=progress.started + 4):
            state.global_step = 7
            callback.on_step_end(SimpleNamespace(), state, control)
        rows = [json.loads(line) for line in (Path(temp) / "metrics.jsonl").read_text().splitlines()]
        assert [row["step"] for row in rows] == [5, 7]
        assert [row["progress_percent"] for row in rows] == [50, 70]


def synthetic_trainer(progress, root, **options):
    import torch
    from transformers import Trainer, TrainingArguments
    from progress import trainer_callback

    class Model(torch.nn.Module):
        def __init__(self):
            super().__init__()
            self.linear = torch.nn.Linear(2, 1)
            self.calls = 0

        def forward(self, input_ids, labels=None):
            self.calls += 1
            logits = self.linear(input_ids)
            return {"loss": ((logits - labels) ** 2).mean(), "logits": logits}

    model = Model()
    rows = [{"input_ids": torch.tensor([1., 2.]), "labels": torch.tensor([.5])} for _ in range(4)]
    arguments = TrainingArguments(output_dir=str(root), use_cpu=True, report_to=[], disable_tqdm=True,
                                  per_device_eval_batch_size=1, dataloader_pin_memory=False, **options)
    return Trainer(model=model, args=arguments, train_dataset=rows, eval_dataset=rows,
                   compute_metrics=lambda _: {"wer": .25}, callbacks=[trainer_callback(progress)]), model


def test_selection_baseline_contract():
    from audio_ctc import initialize_selection
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-selection-baseline-") as temp:
        for index, (config, expected_calls) in enumerate([
                ({}, 4),
                ({"checkpoint_selection": "post_calibration"}, 0),
                ({"checkpoint_selection": "post_calibration", "selection_baseline_constraints": ["eval_wer"]}, 4)]):
            root = Path(temp) / str(index)
            progress = Progress({"job_id": "baseline", "output_root": str(root)})
            trainer, model = synthetic_trainer(progress, root / "trainer")
            selection, constraints = {}, {"eval_dev-clean_wer": .05}
            initialize_selection(trainer, config, selection, constraints, progress)
            assert model.calls == expected_calls
            assert selection["selected_step"] == 0
            assert selection["constraints"]["eval_dev-clean_wer"] == .05
            if expected_calls:
                assert selection["baseline_metrics"]["eval_wer"] == .25
                if config.get("selection_baseline_constraints"):
                    assert constraints["eval_wer"] == .25
            else:
                assert selection["baseline_evaluation"] == "deferred_to_calibration"
                assert "baseline_metrics" not in selection
            assert json.loads((root / "model-selection.json").read_text()) == selection


def test_real_validation_loop_can_stop():
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-validation-stop-") as temp:
        root = Path(temp)
        progress = Progress({"job_id": "validation", "output_root": str(root)})
        trainer, model = synthetic_trainer(progress, root / "trainer")
        checks = 0

        def stop_after_first_batch():
            nonlocal checks
            checks += 1
            if checks == 2:
                progress.stop_reason = "time_limit"
                return True
            return False

        with patch.object(progress, "should_stop", side_effect=stop_after_first_batch):
            try:
                trainer.evaluate()
            except InterruptedError as error:
                assert "Validation stopped at optimizer step 0: time_limit" == str(error)
            else:
                raise AssertionError("validation must stop before the remaining batches")
        assert model.calls == 2
        rows = [json.loads(line) for line in (root / "metrics.jsonl").read_text().splitlines()]
        assert any(row.get("phase") == "validating" and row.get("validation_batches") == 1 for row in rows)


def test_validation_stop_retains_completed_work():
    import torch
    from safetensors.torch import load_file
    from audio_ctc import train_reader
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-validation-export-") as temp:
        root = Path(temp)
        progress = Progress({"job_id": "training", "output_root": str(root)})
        trainer, model = synthetic_trainer(progress, root / "trainer", max_steps=5,
                                         per_device_train_batch_size=1, eval_strategy="steps",
                                         eval_steps=1, save_steps=1)
        original = model.linear.weight.detach().clone()

        def stop_in_validation():
            if not model.training:
                progress.stop_reason = "time_limit"
                return True
            return False

        with patch.object(progress, "should_stop", side_effect=stop_in_validation):
            detail = train_reader(trainer, {}, progress)
        checkpoint = root / "trainer/checkpoint-1"
        assert trainer.state.global_step == 1 and model.calls == 2
        assert "optimizer step 1: time_limit" in detail
        assert (checkpoint / "optimizer.pt").is_file()
        assert (checkpoint / "scheduler.pt").is_file()
        assert json.loads((checkpoint / "trainer_state.json").read_text())["global_step"] == 1
        assert not torch.equal(model.linear.weight, original), "completed learning was lost"
        assert torch.equal(model.linear.weight, load_file(checkpoint / "model.safetensors")["linear.weight"])
        assert not trainer.is_in_train
        rows = [json.loads(line) for line in (root / "metrics.jsonl").read_text().splitlines()]
        assert not any("eval_wer" in row for row in rows), "partial validation became a complete score"


def test_validation_stop_restores_selected_weights_after_saving_current_state():
    import torch
    from safetensors.torch import load_file
    from audio_ctc import train_reader
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-selected-export-") as temp:
        root = Path(temp)
        progress = Progress({"job_id": "training", "output_root": str(root)})
        trainer, model = synthetic_trainer(progress, root / "trainer", max_steps=5,
                                         per_device_train_batch_size=1, eval_strategy="steps",
                                         eval_steps=1, save_steps=1, load_best_model_at_end=True,
                                         metric_for_best_model="wer", greater_is_better=False)

        def stop_in_second_validation():
            if trainer.state.global_step == 2 and not model.training:
                progress.stop_reason = "operator_stop"
                return True
            return False

        with patch.object(progress, "should_stop", side_effect=stop_in_second_validation):
            detail = train_reader(trainer, {}, progress)
        first = load_file(root / "trainer/checkpoint-1/model.safetensors")["linear.weight"]
        second = load_file(root / "trainer/checkpoint-2/model.safetensors")["linear.weight"]
        assert not torch.equal(first, second), "the latest optimizer state was overwritten by selected weights"
        assert torch.equal(model.linear.weight, first), "export did not restore the selected checkpoint"
        assert trainer.state.best_model_checkpoint == str(root / "trainer/checkpoint-1")
        assert (root / "trainer/checkpoint-2/optimizer.pt").is_file()
        assert "optimizer step 2: operator_stop" in detail


def test_final_validation_stop_keeps_trained_weights_without_partial_scores():
    import torch
    from audio_ctc import evaluate_reader
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-final-validation-stop-") as temp:
        root = Path(temp)
        progress = Progress({"job_id": "training", "output_root": str(root)})
        trainer, model = synthetic_trainer(progress, root / "trainer", max_steps=1,
                                         per_device_train_batch_size=1, save_steps=1)
        trainer.train()
        selected = model.linear.weight.detach().clone()
        checkpoint = root / "trainer/checkpoint-1"
        optimizer = (checkpoint / "optimizer.pt").read_bytes()
        progress.stop_reason = "gpu_budget"
        with patch.object(progress, "should_stop", return_value=True):
            measured, detail = evaluate_reader(trainer, progress, metric_key_prefix="eval_en")
        assert measured == {} and "optimizer step 1: gpu_budget" in detail
        assert torch.equal(model.linear.weight, selected)
        assert (checkpoint / "optimizer.pt").read_bytes() == optimizer
        rows = [json.loads(line) for line in (root / "metrics.jsonl").read_text().splitlines()]
        assert not any("eval_en_wer" in row for row in rows)


def test_validation_stop_does_not_hide_other_interruptions():
    from audio_ctc import train_reader
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-validation-interruption-") as temp:
        root = Path(temp)
        progress = Progress({"job_id": "training", "output_root": str(root)})
        trainer, _ = synthetic_trainer(progress, root / "trainer")
        progress.stop_reason = "time_limit"
        with patch.object(trainer, "train", side_effect=InterruptedError("unrelated input error")):
            try:
                train_reader(trainer, {}, progress)
            except InterruptedError as error:
                assert str(error) == "unrelated input error"
            else:
                raise AssertionError("an unrelated interruption must propagate")
        with patch.object(progress, "should_stop", return_value=True):
            try:
                train_reader(trainer, {}, progress)
            except InterruptedError as error:
                assert "before its first optimizer step" in str(error)
            else:
                raise AssertionError("a stop before training must not report completed learning")
        assert not list((root / "trainer").glob("checkpoint-*"))


def test_expired_training_saves_without_starting_validation():
    from progress import Progress
    with tempfile.TemporaryDirectory(prefix="naim-training-deadline-") as temp:
        root = Path(temp)
        progress = Progress({"job_id": "training", "output_root": str(root)})
        trainer, model = synthetic_trainer(progress, root / "trainer", max_steps=5,
                                         per_device_train_batch_size=1, eval_strategy="steps",
                                         eval_steps=1, save_steps=1)
        checks = 0

        def stop_after_first_step():
            nonlocal checks
            checks += 1
            if checks > 1:
                progress.stop_reason = "time_limit"
                return True
            return False

        with patch.object(progress, "should_stop", side_effect=stop_after_first_step):
            trainer.train()
        assert trainer.state.global_step == 1
        assert model.calls == 1, "a final full validation must not start after the time limit"
        assert (root / "trainer/checkpoint-1/trainer_state.json").is_file()


def test_validation_contract(runner) -> None:
    try:
        runner.job_output_root({"job_id": "missing-output"})
    except ValueError as error:
        assert "output_root" in str(error)
    else:
        raise AssertionError("job_output_root should reject jobs without output_root")


def test_preparation_cancellation_contract(runner) -> None:
    with tempfile.TemporaryDirectory(prefix="naim-training-cancel-") as temp:
        root = Path(temp)
        job = {"job_id": "cancelled-preparation", "assignment_id": 7,
               "output_root": str(root / "out"), "runner_profile": "speech-data",
               "method": "dataset_prepare", "training_config": {}}
        write_json(root / "job.json", job)
        with patch("sys.argv", ["runner", "--job-file", str(root / "job.json")]), \
             patch("speech_dataset.prepare", side_effect=InterruptedError("operator stop")):
            assert runner.main() == 0
        report = json.loads((root / "out/training-report.json").read_text())
        assert report["status"] == "stopped"
        assert "error_message" not in report
        assert report["stop_detail"] == "operator stop"


def test_model_load_kwargs_contract(runner) -> None:
    lora_kwargs = runner.build_model_load_kwargs(
        {"method": "sft_lora"},
        {"device_map": {"": 0}},
    )
    assert lora_kwargs["trust_remote_code"] is False
    assert lora_kwargs["device_map"] == {"": 0}
    assert "load_in_4bit" not in lora_kwargs
    assert "quantization_config" not in lora_kwargs
    for forbidden in ["cpu", "auto", {"": "cpu"}]:
        try:
            runner.build_model_load_kwargs({"method": "sft_lora"}, {"device_map": forbidden})
        except ValueError:
            pass
        else:
            raise AssertionError("CPU offload must be rejected before loading a model")

    trusted_kwargs = runner.build_model_load_kwargs(
        {"method": "sft_lora"},
        {"trust_remote_code": True},
    )
    assert trusted_kwargs["trust_remote_code"] is True

    try:
        runner.build_model_load_kwargs(
            {"method": "sft_lora"},
            {"trust_remote_code": "false"},
        )
    except ValueError as error:
        assert "must be a boolean" in str(error)
    else:
        raise AssertionError("trust_remote_code must reject non-boolean values")

    qlora_kwargs = runner.build_model_load_kwargs(
        {"method": "sft_qlora"},
        {},
        lambda **kwargs: {"bitsandbytes": kwargs},
    )
    assert qlora_kwargs["device_map"] == {"": 0}
    assert qlora_kwargs["quantization_config"] == {"bitsandbytes": {"load_in_4bit": True}}
    assert "load_in_4bit" not in qlora_kwargs

    try:
        runner.build_model_load_kwargs({"method": "sft_qlora"}, {})
    except RuntimeError as error:
        assert "BitsAndBytesConfig" in str(error)
    else:
        raise AssertionError("sft_qlora should require BitsAndBytesConfig")


def test_dataset_format_contract(runner) -> None:
    assert runner.resolve_dataset_format("json") == "json"
    assert runner.resolve_dataset_format("chat_messages") == "json"
    assert runner.resolve_dataset_format("") == "json"


def test_chat_messages_format_contract(runner) -> None:
    text = runner.format_chat_messages(
        [
            {"role": "system", "content": "Answer briefly."},
            {"role": "user", "content": "What is NAIM?"},
            {"role": "assistant", "content": "A local AI infrastructure manager."},
        ]
    )
    assert "System: Answer briefly." in text
    assert "User: What is NAIM?" in text
    assert "Assistant: A local AI infrastructure manager." in text

    class TemplateTokenizer:
        def apply_chat_template(self, messages, tokenize=False, add_generation_prompt=False):
            assert tokenize is False
            assert add_generation_prompt is False
            return "<chat>" + "|".join(item["content"] for item in messages)

    templated = runner.format_chat_messages(
        [{"role": "user", "content": "hello"}],
        TemplateTokenizer(),
    )
    assert templated == "<chat>hello"

    for invalid in (None, [], [{"role": "user", "content": ""}], ["bad"]):
        try:
            runner.format_chat_messages(invalid)
        except ValueError:
            pass
        else:
            raise AssertionError("invalid chat_messages row should fail validation")


def test_chat_messages_dataset_normalization_contract(runner) -> None:
    class FakeDataset:
        column_names = ["messages", "metadata"]

        def __init__(self):
            self.remove_columns = None

        def map(self, callback, remove_columns=None):
            self.remove_columns = remove_columns
            rendered = callback(
                {
                    "messages": [
                        {"role": "user", "content": "hello"},
                        {"role": "assistant", "content": "hi"},
                    ],
                    "metadata": "kept",
                }
            )
            assert rendered["text"] == "User: hello\nAssistant: hi"
            return self

    dataset = FakeDataset()
    normalized, text_field = runner.normalize_chat_dataset_if_needed(
        dataset,
        {"dataset_format": "chat_messages"},
        {"messages_field": "messages", "dataset_text_field": "text"},
        None,
    )
    assert normalized is dataset
    assert text_field == "text"
    assert dataset.remove_columns == ["messages"]


def test_real_sft_contract_if_enabled(runner) -> None:
    if os.environ.get("NAIM_TRAINING_RUN_REAL_SFT") not in {"1", "true", "TRUE", "yes", "YES"}:
        return
    model_path = os.environ.get("NAIM_TRAINING_TEST_MODEL", "sshleifer/tiny-gpt2")
    dataset_format = os.environ.get("NAIM_TRAINING_TEST_DATASET_FORMAT", "json")
    with tempfile.TemporaryDirectory(prefix="naim-training-runner-real-") as temp:
        root = Path(temp)
        dataset_path = root / "train.jsonl"
        if dataset_format == "chat_messages":
            rows = [
                {
                    "messages": [
                        {"role": "system", "content": "You are a concise NAIM training smoke assistant."},
                        {"role": "user", "content": "Name one NAIM capability."},
                        {"role": "assistant", "content": "NAIM can manage local inference planes."},
                    ]
                },
                {
                    "messages": [
                        {"role": "user", "content": "What stores training progress?"},
                        {"role": "assistant", "content": "Training progress is stored in RocksDB."},
                    ]
                },
                {
                    "messages": [
                        {"role": "user", "content": "What does the runner save?"},
                        {"role": "assistant", "content": "It saves a LoRA adapter and a training report."},
                    ]
                },
            ]
        else:
            rows = [
                {"text": "NAIM training smoke sample one."},
                {"text": "NAIM training smoke sample two."},
                {"text": "NAIM training smoke sample three."},
            ]
        dataset_path.write_text(
            "\n".join(json.dumps(row) for row in rows) + "\n",
            encoding="utf-8",
        )
        output_root = root / "out"
        runner.run_trl_sft(
            {
                "job_id": "runner-real",
                "method": "sft_lora",
                "base_model_path": model_path,
                "dataset_source": str(dataset_path),
                "dataset_format": dataset_format,
                "output_root": str(output_root),
                "adapter_artifact_path": str(output_root / "adapter"),
                "training_config": {
                    "dataset_text_field": "text",
                    "max_seq_length": 64,
                    "per_device_train_batch_size": 1,
                    "gradient_accumulation_steps": 1,
                    "num_train_epochs": 1,
                    "logging_steps": 1,
                    "save_steps": 5,
                    "save_total_limit": 1,
                },
            }
        )
        assert (output_root / "dry-run.json").exists()
        assert not (output_root / "adapter" / "adapter_config.json").exists()
        assert (output_root / "training-report.json").exists()


def test_budget_stops_before_model_load(runner):
    for shared in [False, True]:
        with tempfile.TemporaryDirectory(prefix="naim-budget-launch-") as temporary:
            root = Path(temporary)
            output = root / "run"; output.mkdir()
            ledger = (root if shared else output) / "gpu-budget.jsonl"
            ledger.write_text(json.dumps({"job_id": "earlier", "assignment_id": 1, "gpu_seconds": 3600}) + "\n")
            config = {"gpu_ids": ["0", "3"], "gpu_budget_hours": 1,
                      "dataset_artifact": {"version": "must-not-be-opened"}, "dataset_root": "/missing/cache"}
            if shared: config["gpu_budget_path"] = str(ledger)
            job = {"job_id": "budget-launch", "assignment_id": 2, "method": "ctc_head", "runner_profile": "hf-audio-ctc",
                   "base_model_path": "/missing/model", "dataset_source": "/missing/train.jsonl", "output_root": str(output),
                   "training_config": config}
            write_json(root / "job.json", job)
            with patch("sys.argv", ["runner", "--job-file", str(root / "job.json")]):
                assert runner.main() == 0
            report = json.loads((output / "training-report.json").read_text())
            assert report["status"] == "stopped" and report["stop_reason"] == "gpu_budget"
            assert report["gpu_budget_used_hours"] >= 1
            assert len(ledger.read_text().splitlines()) == 2


def test_speech_trainer_framework_keywords():
    import ast
    import inspect
    from transformers import Trainer
    tree = ast.parse(Path(__file__).with_name("audio_ctc.py").read_text())
    subclass = next(node for node in ast.walk(tree) if isinstance(node, ast.ClassDef) and node.name == "SpeechTrainer")
    for method in (node for node in subclass.body if isinstance(node, ast.FunctionDef) and node.name.startswith("_")):
        parent = getattr(Trainer, method.name)
        keywords = {name for name, parameter in inspect.signature(parent).parameters.items()
                    if name != "self" and parameter.kind in {parameter.POSITIONAL_OR_KEYWORD, parameter.KEYWORD_ONLY}}
        accepted = {parameter.arg for parameter in [*method.args.args, *method.args.kwonlyargs]}
        assert method.args.kwarg or keywords <= accepted, f"{method.name} rejects framework keywords: {keywords - accepted}"


def main() -> int:
    test_selection_baseline_contract()
    test_real_validation_loop_can_stop()
    test_validation_stop_retains_completed_work()
    test_validation_stop_restores_selected_weights_after_saving_current_state()
    test_final_validation_stop_keeps_trained_weights_without_partial_scores()
    test_validation_stop_does_not_hide_other_interruptions()
    test_expired_training_saves_without_starting_validation()
    test_speech_trainer_framework_keywords()
    test_download_progress_contract()
    test_step_progress_without_loss_log()
    runner = load_runner()
    test_dry_run_contract(runner)
    test_rocm_assignment(runner)
    test_validation_contract(runner)
    test_preparation_cancellation_contract(runner)
    test_budget_stops_before_model_load(runner)
    test_model_load_kwargs_contract(runner)
    test_dataset_format_contract(runner)
    test_chat_messages_format_contract(runner)
    test_chat_messages_dataset_normalization_contract(runner)
    test_real_sft_contract_if_enabled(runner)
    print("ok: training-runner")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

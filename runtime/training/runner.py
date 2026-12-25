#!/usr/bin/env python3
import argparse
import inspect
import json
import os
import time
from pathlib import Path

from progress import Progress, trainer_callback


def load_job(path: Path) -> dict:
    with path.open("r", encoding="utf-8") as handle:
        payload = json.load(handle)
    if not isinstance(payload, dict):
        raise ValueError("training job file must contain a JSON object")
    return payload


def write_json(path: Path, payload: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8") as handle:
        json.dump(payload, handle, ensure_ascii=False, indent=2)
        handle.write("\n")


def append_jsonl(path: Path, payload: dict) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("a", encoding="utf-8") as handle:
        handle.write(json.dumps(payload, ensure_ascii=False) + "\n")


def is_dry_run(job: dict) -> bool:
    config = job.get("training_config") if isinstance(job.get("training_config"), dict) else {}
    value = os.environ.get("NAIM_TRAINING_DRY_RUN", "")
    if value.lower() in {"1", "true", "yes", "on"}:
        return True
    return bool(config.get("dry_run", False))


def job_output_root(job: dict) -> Path:
    value = job.get("output_root") or os.environ.get("NAIM_TRAINING_OUTPUT_ROOT")
    if not value:
        raise ValueError("training job is missing output_root")
    return Path(value)


def trust_remote_code_enabled(config: dict) -> bool:
    value = config.get("trust_remote_code", False)
    if not isinstance(value, bool):
        raise ValueError("training_config.trust_remote_code must be a boolean")
    return value


def verify_rocm_assignment(job: dict) -> None:
    if job.get("training_gpu_backend") != "rocm":
        return
    import torch

    devices = job["training_config"]["gpu_ids"]
    if not torch.version.hip or not torch.cuda.is_available():
        raise ValueError("the assigned AMD GPUs require the ROCm training runtime")
    if torch.cuda.device_count() != len(devices):
        raise ValueError("visible ROCm device count differs from the training assignment")


def build_model_load_kwargs(job: dict, config: dict, quantization_config_factory=None) -> dict:
    device_map = {"": int(os.environ["LOCAL_RANK"])} if "LOCAL_RANK" in os.environ else config.get("device_map", {"": 0})
    if not isinstance(device_map, dict) or not device_map or any(not ((isinstance(value, int) and value >= 0) or (isinstance(value, str) and value.startswith("cuda"))) for value in device_map.values()):
        raise ValueError("training device_map must use explicit CUDA devices; CPU offload is disabled")
    kwargs = {
        "trust_remote_code": trust_remote_code_enabled(config),
        "device_map": device_map,
    }
    if job.get("method") != "sft_qlora":
        return kwargs
    if quantization_config_factory is None:
        raise RuntimeError("sft_qlora requires transformers BitsAndBytesConfig")
    kwargs["quantization_config"] = quantization_config_factory(load_in_4bit=True)
    return kwargs


def resolve_dataset_format(dataset_format: str) -> str:
    if dataset_format == "chat_messages":
        return "json"
    return dataset_format or "json"


def format_chat_messages(messages, tokenizer=None) -> str:
    if not isinstance(messages, list):
        raise ValueError("chat_messages dataset row must contain a messages list")
    normalized = []
    for item in messages:
        if not isinstance(item, dict):
            raise ValueError("chat_messages entries must be objects")
        role = str(item.get("role") or "user").strip() or "user"
        content = str(item.get("content") or "").strip()
        if content:
            normalized.append({"role": role, "content": content})
    if not normalized:
        raise ValueError("chat_messages dataset row has no non-empty message content")
    if tokenizer is not None and hasattr(tokenizer, "apply_chat_template"):
        try:
            rendered = tokenizer.apply_chat_template(
                normalized,
                tokenize=False,
                add_generation_prompt=False,
            )
            if isinstance(rendered, str) and rendered.strip():
                return rendered
        except Exception:
            pass
    return "\n".join(f"{entry['role'].title()}: {entry['content']}" for entry in normalized)


def normalize_chat_dataset_if_needed(dataset, job: dict, config: dict, tokenizer):
    if (job.get("dataset_format") or config.get("dataset_format")) != "chat_messages":
        return dataset, config.get("dataset_text_field", "text")
    messages_field = config.get("messages_field", "messages")
    dataset_text_field = config.get("dataset_text_field", "text")
    if dataset_text_field == messages_field:
        dataset_text_field = "_naim_training_text"

    def render_row(row):
        return {
            dataset_text_field: format_chat_messages(row.get(messages_field), tokenizer),
        }

    remove_columns = [messages_field] if messages_field in dataset.column_names else None
    return dataset.map(render_row, remove_columns=remove_columns), dataset_text_field


def run_dry_job(job: dict) -> None:
    output_root = job_output_root(job)
    metrics_path = output_root / "metrics.jsonl"
    logs_path = output_root / "logs.jsonl"
    progress = Progress(job)
    for step in range(1, 4):
        append_jsonl(
            metrics_path,
            {
                "step": step,
                "simulated": True,
                "attempt": job.get("assignment_id", 0),
                "progress_percent": step * 30,
                "ts": int(time.time()),
            },
        )
        append_jsonl(
            logs_path,
            {
                "level": "info",
                "message": f"launch validation step {step}/3",
                "ts": int(time.time()),
            },
        )
        time.sleep(0.05)
    write_json(
        output_root / "dry-run.json",
        {
            "job_id": job.get("job_id"),
            "base_model_path": job.get("base_model_path"),
            "method": job.get("method", "sft_lora"),
            "dry_run": True,
        },
    )
    progress.report("completed", artifact_type="dry_run")


def run_trl_sft(job: dict, progress=None) -> None:
    try:
        from datasets import load_dataset
        from peft import LoraConfig
        from transformers import AutoModelForCausalLM, AutoTokenizer, TrainingArguments
        try:
            from transformers import BitsAndBytesConfig
        except Exception:
            BitsAndBytesConfig = None
        from trl import SFTTrainer
        try:
            from trl import SFTConfig
        except Exception:
            SFTConfig = None
    except Exception as error:
        raise RuntimeError(
            "training runtime dependencies are unavailable; rebuild naim/training-python-deps"
        ) from error

    import torch
    if not torch.cuda.is_available():
        raise ValueError("text training requires CUDA; CPU fallback is disabled")
    output_root = job_output_root(job)
    adapter_root = Path(job.get("adapter_artifact_path") or output_root / "adapter")
    config = job.get("training_config") if isinstance(job.get("training_config"), dict) else {}
    base_model_path = job.get("base_model_path")
    dataset_source = job.get("dataset_source")
    if not base_model_path:
        raise ValueError("training job is missing base_model_path")
    if not dataset_source:
        raise ValueError("training job is missing dataset_source")

    synchronous = "training_group" not in job and bool(job.get("lora_group") or config.get("lora_peer_node") or config.get("lora_sync"))
    if synchronous and (trust_remote_code_enabled(config) or job["method"] != "sft_lora"):
        raise ValueError("synchronous LoRA requires a local model without remote code")
    dataset_format = resolve_dataset_format(
        job.get("dataset_format") or config.get("dataset_format") or "json"
    )
    dataset_split = config.get("dataset_split", "train")
    dataset = load_dataset(dataset_format, data_files=dataset_source, split=dataset_split)

    tokenizer = AutoTokenizer.from_pretrained(
        base_model_path,
        trust_remote_code=trust_remote_code_enabled(config),
    )
    if tokenizer.pad_token is None:
        tokenizer.pad_token = tokenizer.eos_token
    dataset, dataset_text_field = normalize_chat_dataset_if_needed(dataset, job, config, tokenizer)
    options = build_model_load_kwargs(job, config, BitsAndBytesConfig)
    if synchronous:
        options.update(local_files_only=True, use_safetensors=True)
    model = AutoModelForCausalLM.from_pretrained(base_model_path, **options)
    if os.environ.get("NAIM_GROUP_SPEC"):
        torch.manual_seed(int(config.get("seed", 42)))
    peft_config = LoraConfig(
        r=int(config.get("lora_r", 16)),
        lora_alpha=int(config.get("lora_alpha", 32)),
        lora_dropout=float(config.get("lora_dropout", 0.05)),
        bias="none",
        task_type="CAUSAL_LM",
    )
    if synchronous:
        from synchronous_lora import train
        train(job, progress, model, tokenizer, dataset, dataset_text_field, peft_config)
        return
    from group_optimizer import rank_seed
    training_arg_values = {
        "data_seed": rank_seed(config.get("seed", 42)),
        "output_dir": str(output_root),
        "per_device_train_batch_size": int(config.get("per_device_train_batch_size", 1)),
        "gradient_accumulation_steps": int(config.get("gradient_accumulation_steps", 8)),
        "learning_rate": float(config.get("learning_rate", 2e-4)),
        "num_train_epochs": float(config.get("num_train_epochs", 1)),
        "logging_steps": int(config.get("logging_steps", 1)),
        "save_steps": int(config.get("save_steps", 100)),
        "save_total_limit": int(config.get("save_total_limit", 2)),
        "max_steps": int(config.get("max_steps", -1)),
        "seed": int(config.get("seed", 42)),
        "bf16": bool(config.get("bf16", False)),
        "ddp_find_unused_parameters": False,
        "report_to": [],
    }
    max_seq_length = int(config.get("max_seq_length", 2048))
    if SFTConfig is not None:
        sft_config_params = inspect.signature(SFTConfig.__init__).parameters
        if "dataset_text_field" in sft_config_params:
            training_arg_values["dataset_text_field"] = dataset_text_field
        if "max_seq_length" in sft_config_params:
            training_arg_values["max_seq_length"] = max_seq_length
        elif "max_length" in sft_config_params:
            training_arg_values["max_length"] = max_seq_length
        training_args = SFTConfig(
            **{
                key: value
                for key, value in training_arg_values.items()
                if key in sft_config_params
            }
        )
    else:
        training_args = TrainingArguments(**training_arg_values)

    trainer_params = inspect.signature(SFTTrainer.__init__).parameters
    trainer_args = {
        "model": model,
        "args": training_args,
        "train_dataset": dataset,
        "peft_config": peft_config,
    }
    if "tokenizer" in trainer_params:
        trainer_args["tokenizer"] = tokenizer
    elif "processing_class" in trainer_params:
        trainer_args["processing_class"] = tokenizer
    if "dataset_text_field" in trainer_params:
        trainer_args["dataset_text_field"] = dataset_text_field
    if "max_seq_length" in trainer_params:
        trainer_args["max_seq_length"] = max_seq_length
    progress = progress or Progress(job)
    trainer_args["callbacks"] = [trainer_callback(progress)]
    trainer = SFTTrainer(**trainer_args)
    trainer.train(resume_from_checkpoint=config.get("resume_from_checkpoint"))
    if trainer.is_world_process_zero():
        trainer.model.save_pretrained(adapter_root)
        tokenizer.save_pretrained(adapter_root)
        from model_artifact import model_quantization, package_size
        progress.report("stopped" if progress.stop_reason else "completed",
                        adapter_artifact_path=str(adapter_root), step=trainer.state.global_step,
                        model_size_bytes=package_size(adapter_root), quantization="none",
                        base_quantization=model_quantization(trainer.model))


def main() -> int:
    parser = argparse.ArgumentParser(description="Run a NAIM model training job")
    parser.add_argument("--job-file", required=True)
    args = parser.parse_args()

    job = load_job(Path(args.job_file))
    job_output_root(job)
    group_worker = "training_group" in job and "NAIM_GROUP_SPEC" in os.environ
    progress = Progress(job, group_worker=group_worker)
    progress.emit("logs", level="info", message="training runner started")
    try:
        if not is_dry_run(job) and job.get("method") != "dataset_prepare" and progress.should_stop():
            progress.report("stopped")
            return 0
        if "training_group" in job and not group_worker:
            from group_launcher import launch
            launch(job, progress)
            return 0
        verify_rocm_assignment(job)
        if job.get("training_config", {}).get("dataset_artifact") and not job.get("training_config", {}).get("input_preparation"):
            from speech_dataset import materialize
            materialize(job, progress)
        if not is_dry_run(job) and job.get("method") != "dataset_prepare" and progress.should_stop():
            progress.report("stopped")
            return 0
        from contextlib import nullcontext
        from group_optimizer import synchronize
        with nullcontext() if job.get("runner_profile") == "naim-executor" else synchronize():
            if job.get("runner_profile") == "naim-executor":
                from executor_runtime import run
                run(job, progress)
            elif job.get("training_config", {}).get("input_preparation"):
                from input_verification import prepare_inputs
                prepare_inputs(job, progress)
            elif job.get("training_config", {}).get("checkpoint_export"):
                from speech_checkpoint import restore
                restore(job, progress)
            elif job.get("training_config", {}).get("inspection_only"):
                from inspection import inspect_job
                inspect_job(job, progress)
            elif job.get("runner_profile") == "speech-data" and not is_dry_run(job):
                from speech_dataset import prepare
                prepare(job, progress)
            elif is_dry_run(job):
                run_dry_job(job)
                progress.report("completed", artifact_type="dry_run")
            elif job.get("runner_profile", "hf-trl-sft") == "hf-audio-ctc":
                if job.get("method") == "ctc_cache":
                    from speech_cache import build
                    build(job, progress)
                elif job.get("method") == "ctc_calibrate":
                    if job["training_config"].get("checkpoint_mode") == "all_saved":
                        from speech_candidate_calibration import run_job
                    else:
                        from speech_calibration import run_job
                    run_job(job, progress)
                elif job.get("method") == "ctc_audit":
                    from speech_audit import run_job
                    run_job(job, progress)
                elif job.get("method") == "ctc_evaluate":
                    from benchmark_asr import run_job
                    run_job(job, progress)
                else:
                    from audio_ctc import train
                    train(job, progress)
            elif job.get("runner_profile") == "hf-audio-punct":
                from speech_punctuation import train
                train(job, progress)
            elif job.get("method") == "sft_evaluate":
                from text_evaluation import run_job
                run_job(job, progress)
            elif job.get("runner_profile", "hf-trl-sft") == "hf-trl-sft":
                run_trl_sft(job, progress)
            else:
                raise ValueError("unsupported training runner profile")
    except InterruptedError as error:
        progress.emit("logs", level="info", message=str(error))
        progress.report("stopped", stop_detail=str(error))
    except Exception as error:
        progress.emit("logs", level="error", message=str(error))
        progress.report("failed", error_message=str(error))
        raise
    progress.emit("logs", level="info", message="training runner completed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

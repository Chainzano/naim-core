"""CUDA causal-language training with Transformers, PEFT and TRL."""
import gc
import json
from pathlib import Path

from executor_sdk import request, result
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output, records
from progress import atomic_json, trainer_callback


def dataset(package, split, params, tokenizer, preference=False):
    from datasets import Dataset
    rows = list(records(package, split))
    if not rows:
        raise ValueError("language training and checks require a nonempty split")
    data = Dataset.from_list(rows)
    if preference:
        required = {"prompt", "chosen", "rejected"}
        if not required.issubset(data.column_names):
            raise ValueError("preference data needs prompt, chosen and rejected columns")
        return data.select_columns(sorted(required))
    def tokenize(row):
        if params.get("method") == "dpo_full":
            if isinstance(row["prompt"], str) and isinstance(row["chosen"], str):
                text = row["prompt"] + row["chosen"]
            else:
                text = tokenizer.apply_chat_template(row["prompt"] + row["chosen"], tokenize=False, add_generation_prompt=False)
        elif params["input_format"] == "messages":
            text = tokenizer.apply_chat_template(row["messages"], tokenize=False, add_generation_prompt=False)
        else:
            text = row["text"]
        if not isinstance(text, str) or not text.strip():
            raise ValueError("every language row needs nonempty text or messages")
        if tokenizer.eos_token and not text.endswith(tokenizer.eos_token):
            text += tokenizer.eos_token
        encoded = tokenizer(text, truncation=True, max_length=params["max_tokens"])
        encoded["labels"] = list(encoded["input_ids"])
        return encoded
    return data.map(tokenize, remove_columns=data.column_names)


def model(path, method, params, auto_class=None, *, weights_only=False):
    import torch
    from transformers import AutoConfig, AutoModelForCausalLM, BitsAndBytesConfig
    auto_class = auto_class or AutoModelForCausalLM
    dtype = torch.bfloat16 if params["precision"] == "bf16" else torch.float32
    if method == "pretrain" and not weights_only:
        loaded = auto_class.from_config(AutoConfig.from_pretrained(path, local_files_only=True, trust_remote_code=False))
        return loaded.to(device="cuda:0", dtype=dtype)
    kwargs = {"local_files_only": True, "trust_remote_code": False, "dtype": dtype, "device_map": {"": 0}}
    if method == "sft_qlora":
        kwargs["quantization_config"] = BitsAndBytesConfig(load_in_4bit=True, bnb_4bit_quant_type="nf4", bnb_4bit_compute_dtype=dtype)
    loaded = auto_class.from_pretrained(path, **kwargs)
    if method in {"sft_lora", "sft_qlora"}:
        from peft import LoraConfig, get_peft_model, prepare_model_for_kbit_training
        if method == "sft_qlora": loaded = prepare_model_for_kbit_training(loaded)
        loaded = get_peft_model(loaded, LoraConfig(r=params["lora_rank"], lora_alpha=params["lora_rank"] * 2,
                                   task_type="CAUSAL_LM", target_modules="all-linear", bias="none"))
    if any(parameter.device.type != "cuda" for parameter in loaded.parameters()):
        raise ValueError("language model parameters must stay on CUDA")
    return loaded


def main():
    import torch
    from transformers import AutoModelForCausalLM, AutoTokenizer, DataCollatorForSeq2Seq, Trainer, TrainingArguments, set_seed
    value = request(); cuda(value)
    params = value["parameters"]
    data = checked_input(value, "dataset")
    source = checked_input(value, "model")
    root = Path(value["output_root"])
    source_path = source["path"]
    tokenizer = AutoTokenizer.from_pretrained(source_path, local_files_only=True, trust_remote_code=False)
    if tokenizer.pad_token_id is None: tokenizer.pad_token = tokenizer.eos_token
    set_seed(params["seed"])
    progress = FrameworkProgress(value)
    if value["operation"] == "train":
        from training_checkpoint import TrainerCheckpoint
        recovery = TrainerCheckpoint(value, "transformers-text")
        method = params["method"]
        weights_only = (value.get("recovery_input") or {}).get("mode") == "weights_only"
        loaded = model(source_path, method, params, weights_only=weights_only)
        preference = method == "dpo_full"
        train = dataset(data, "train", params, tokenizer, preference)
        validation = dataset(data, "validation", params, tokenizer, preference)
        arguments = {"output_dir": str(root / "checkpoints"), "max_steps": params["max_steps"],
                     "learning_rate": params["learning_rate"], "seed": params["seed"],
                     "per_device_train_batch_size": params["batch_size"], "per_device_eval_batch_size": params["batch_size"],
                     "gradient_accumulation_steps": params["gradient_accumulation_steps"],
                     "save_steps": params["checkpoint_steps"], "save_total_limit": 2,
                     "logging_steps": 1, "report_to": [], "bf16": params["precision"] == "bf16",
                     "use_cpu": False, "eval_strategy": "no"}
        if preference:
            from trl import DPOTrainer, DPOConfig
            trainer = DPOTrainer(model=loaded, args=DPOConfig(**arguments, max_length=params["max_tokens"]),
                                 train_dataset=train, eval_dataset=validation, processing_class=tokenizer,
                                 callbacks=[trainer_callback(progress), recovery.callback()])
        else:
            trainer = Trainer(model=loaded, args=TrainingArguments(**arguments), train_dataset=train,
                              eval_dataset=validation, processing_class=tokenizer,
                              data_collator=DataCollatorForSeq2Seq(tokenizer, label_pad_token_id=-100),
                              callbacks=[trainer_callback(progress), recovery.callback()])
        trainer.train(resume_from_checkpoint=recovery.resume_path)
        checkpoint = recovery.output(trainer)
        target = root / "model"; target.mkdir()
        steps = trainer.state.global_step
        if method == "sft_qlora":
            # Export a full model, not a directory that depends on a worker's
            # private base-model cache or its quantization state.
            adapter = root / "adapter"
            trainer.model.save_pretrained(adapter)
            del loaded, trainer
            gc.collect(); torch.cuda.empty_cache()
            from peft import PeftModel
            base = AutoModelForCausalLM.from_pretrained(source_path, local_files_only=True, trust_remote_code=False,
                                                       dtype=torch.bfloat16, device_map={"": 0})
            loaded = PeftModel.from_pretrained(base, adapter).merge_and_unload()
        elif method == "sft_lora":
            loaded = trainer.model.merge_and_unload()
        else:
            loaded = trainer.model
        loaded.save_pretrained(target, safe_serialization=True)
        tokenizer.save_pretrained(target)
        atomic_json(target / "training.json", {"parameters": params, "base_model_id": source["sha256"],
                    "dataset_id": data["sha256"], "steps": steps, "runtime_image": value["resources"]["image"],
                    "initialization": "complete_state" if recovery.resume_path else
                        ("random_weights" if method == "pretrain" and not weights_only else "model_weights")})
        outputs = {"model": model_output(value, target, "text", "transformers-causal-lm-v1", quantization="none")}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        saved = json.loads((Path(source_path) / "training.json").read_text())["parameters"]
        # A final likelihood check uses every row of its selected split. It
        # does not use held-out results to update or select model weights.
        loaded = model(source_path, "sft_full", saved)
        test = dataset(data, params["split"], saved, tokenizer)
        trainer = Trainer(model=loaded, args=TrainingArguments(output_dir=str(root / "evaluation"),
                          per_device_eval_batch_size=params["batch_size"], report_to=[], use_cpu=False,
                          prediction_loss_only=True, bf16=saved["precision"] == "bf16"),
                          eval_dataset=test, processing_class=tokenizer,
                          data_collator=DataCollatorForSeq2Seq(tokenizer, label_pad_token_id=-100),
                          callbacks=[trainer_callback(progress)])
        metrics = trainer.evaluate()
        if progress.should_stop(): raise InterruptedError("language evaluation stopped")
        metrics.update({"rows": len(test), "max_tokens": saved["max_tokens"]})
        result({"report": evaluation(value, source, data, params["split"], metrics, load_verified=True, passed=True)})


if __name__ == "__main__":
    main()

"""CUDA causal-language training with Transformers, PEFT and TRL."""
from group_optimizer import rank_seed
import gc
import json
import math
import re
from pathlib import Path

from executor_sdk import request, result
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output, records
from progress import atomic_json, trainer_callback


def context_limit(config, tokenizer, cap=None):
    text = config.get_text_config()
    context_fields = ("max_position_embeddings", "n_positions", "max_seq_len", "max_sequence_length", "seq_length")
    limits = [getattr(text, key, None) for key in context_fields]
    limits.append(tokenizer.model_max_length)
    # Tokenizers with no limit use a sentinel near 1e30.
    limits = [limit for limit in limits if type(limit) is int and 0 < limit < 10**20]
    if cap is not None:
        limits.append(cap)
    if not limits or min(limits) < 2:
        raise ValueError("set a token cap when the model and tokenizer have no usable context limit")
    return min(limits)


def tokenize_sft(row, params, tokenizer, max_tokens):
    messages = params["input_format"] == "messages"
    assistant_only = (messages and params["method"] != "pretrain"
                      and params.get("loss_scope", "assistant") == "assistant")
    if messages:
        encoded = tokenizer.apply_chat_template(row["messages"], tokenize=True, return_dict=True,
                                                return_assistant_tokens_mask=assistant_only)
    else:
        text = row["text"]
        if not isinstance(text, str) or not text.strip():
            raise ValueError("every language row needs nonempty text")
        if tokenizer.eos_token and not text.endswith(tokenizer.eos_token):
            text += tokenizer.eos_token
        encoded = tokenizer(text)
    tokens = encoded["input_ids"]
    mask = encoded.get("assistant_masks") if assistant_only else [1] * len(tokens)
    if mask is None or len(mask) != len(tokens):
        raise ValueError("the tokenizer did not provide an aligned assistant mask")
    side = tokenizer.truncation_side
    start = max(0, len(tokens) - max_tokens) if side == "left" else 0
    retained = slice(start, start + max_tokens)
    ids = tokens[retained]
    labels = [token if keep else -100 for token, keep in zip(ids, mask[retained])]
    if labels:
        # The causal loss shifts labels by one. The first token has no preceding logit.
        labels[0] = -100
    return {"input_ids": ids, "attention_mask": [1] * len(ids), "labels": labels,
            "truncated_rows": len(tokens) > max_tokens,
            "truncated_targets": any(mask[1:start + 1]) or any(mask[start + max_tokens:]),
            "empty_targets": all(label == -100 for label in labels)}


def dataset(package, split, params, tokenizer, max_tokens, preference=False):
    from datasets import Dataset
    rows = list(records(package, split))
    if not rows:
        raise ValueError("language training and checks require a nonempty split")
    if preference:
        required = ("prompt", "chosen", "rejected")
        if any(not all(isinstance(row.get(key), (str, list)) and row[key] for key in required) for row in rows):
            raise ValueError("preference data needs nonempty prompt, chosen and rejected columns")
        return Dataset.from_list(rows).select_columns(required)
    if (params["input_format"] == "messages" and params["method"] != "pretrain"
            and params.get("loss_scope", "assistant") == "assistant"
            and not re.search(r"{%-?\s*generation\s*-?%}", tokenizer.get_chat_template())):
        raise ValueError("assistant-only loss needs a chat template with generation blocks. Set loss scope to all tokens to use this template.")
    data = Dataset.from_list(rows)
    data = data.map(lambda row: tokenize_sft(row, params, tokenizer, max_tokens), remove_columns=data.column_names)
    return scored_rows(data, split)


def scored_rows(data, split, dropped=0):
    keys = ("truncated_rows", "truncated_targets", "empty_targets")
    stats = {"rows": len(data) + dropped, **{key: sum(data[key]) + dropped for key in keys}}
    if stats["empty_targets"] == stats["rows"]:
        raise ValueError(f"{split} has no loss targets in {stats['rows']} rows: {stats}")
    if stats["empty_targets"]:
        data = data.filter(lambda row: not row["empty_targets"])
    stats["scored_rows"] = len(data)
    return data.remove_columns(keys), stats


def preference_rows(data, split, max_tokens, input_rows):
    # Match TRL's keep_start collation and account for the causal one-token shift.
    def inspect(row):
        prompt_size = len(row["prompt_ids"])
        sizes = [len(row["chosen_ids"]), len(row["rejected_ids"])]
        return {"truncated_rows": prompt_size + max(sizes) > max_tokens,
                "truncated_targets": prompt_size + max(sizes) > max_tokens,
                "empty_targets": any(min(prompt_size + size, max_tokens) <= max(prompt_size, 1)
                                     for size in sizes)}
    # TRL can remove prompts that fill the context during preprocessing.
    dropped = input_rows - len(data)
    if not len(data):
        raise ValueError(f"{split} has no loss targets in {input_rows} preference rows. "
                         "Increase the token cap or shorten the prompts.")
    return scored_rows(data.map(inspect), split, dropped)


def preference_metrics(trainer):
    # TRL averages batch metrics, so evaluate a partial final batch separately.
    data = trainer.eval_dataset
    tail = len(data) % trainer.args.per_device_eval_batch_size
    boundary = len(data) - tail
    groups = [data]
    if 0 < tail < len(data):
        groups = [data.select(range(boundary)), data.select(range(boundary, len(data)))]
    keys = {"eval_loss": "eval_loss", "pair_accuracy": "eval_rewards/accuracies",
            "pair_margin": "eval_rewards/margins"}
    totals = dict.fromkeys(keys, 0.0)
    for group in groups:
        trainer.eval_dataset = group
        report = trainer.evaluate()
        for key, source in keys.items():
            value = report.get(source)
            if value is None or not math.isfinite(value):
                raise ValueError(f"preference evaluation did not return a finite {source}")
            totals[key] += len(group) * value
    return {key: value / len(data) for key, value in totals.items()}


def model_dtype(params):
    import torch
    return torch.bfloat16 if params["precision"] == "bf16" else torch.float32


def merge_probe(loaded, sample):
    import torch
    targets = torch.tensor(sample["labels"], device=loaded.device)[1:]
    positions = targets.ne(-100).nonzero(as_tuple=True)[0][:32]
    inputs = torch.tensor([sample["input_ids"]], device=loaded.device)
    loaded.eval()
    with torch.inference_mode():
        logits = loaded(input_ids=inputs, use_cache=False).logits[0, positions].float()
        log_probabilities = logits.log_softmax(dim=-1).gather(1, targets[positions, None]).squeeze(1)
        return logits.argmax(dim=-1).cpu(), log_probabilities.cpu()


def compare_merge(before, after):
    before_tokens, before_scores = before
    after_tokens, after_scores = after
    comparison = {"validation_rows": 1, "target_tokens": len(before_tokens),
                  "top1_agreement": before_tokens.eq(after_tokens).float().mean().item(),
                  "mean_absolute_target_log_probability_change": (before_scores - after_scores).abs().mean().item()}
    if not all(math.isfinite(value) for value in comparison.values()):
        raise ValueError("QLoRA merge comparison returned a nonfinite metric")
    return comparison


def model(path, method, params, auto_class=None, *, weights_only=False):
    from transformers import AutoConfig, AutoModelForCausalLM, BitsAndBytesConfig
    auto_class = auto_class or AutoModelForCausalLM
    dtype = model_dtype(params)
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
        max_tokens = context_limit(loaded.config, tokenizer, params.get("max_tokens"))
        train = dataset(data, "train", params, tokenizer, max_tokens, preference)
        validation = dataset(data, "validation", params, tokenizer, max_tokens, preference)
        arguments = {"output_dir": str(root / "checkpoints"), "max_steps": params["max_steps"],
                     "learning_rate": params["learning_rate"], "seed": params["seed"], "data_seed": rank_seed(params["seed"]),
                     "per_device_train_batch_size": params["batch_size"], "per_device_eval_batch_size": params["batch_size"],
                     "gradient_accumulation_steps": params["gradient_accumulation_steps"],
                     "save_steps": params["checkpoint_steps"], "save_total_limit": 2,
                     "logging_steps": 1, "report_to": [], "bf16": params["precision"] == "bf16",
                     "use_cpu": False, "eval_strategy": "no"}
        if preference:
            from trl import DPOConfig, DPOTrainer
            trainer = DPOTrainer(model=loaded, args=DPOConfig(**arguments, max_length=max_tokens, truncation_mode="keep_start"),
                                 train_dataset=train, eval_dataset=validation, processing_class=tokenizer,
                                 callbacks=[trainer_callback(progress), recovery.callback()])
            trainer.train_dataset, train_stats = preference_rows(trainer.train_dataset, "train", max_tokens, len(train))
            trainer.eval_dataset, validation_stats = preference_rows(trainer.eval_dataset, "validation", max_tokens, len(validation))
        else:
            train, train_stats = train
            validation, validation_stats = validation
            trainer = Trainer(model=loaded, args=TrainingArguments(**arguments), train_dataset=train,
                              eval_dataset=validation, processing_class=tokenizer,
                              data_collator=DataCollatorForSeq2Seq(tokenizer, label_pad_token_id=-100),
                              callbacks=[trainer_callback(progress), recovery.callback()])
        progress.emit("metrics", preprocessing={"train": train_stats, "validation": validation_stats},
                      max_tokens=max_tokens)
        trainer.train(resume_from_checkpoint=recovery.resume_path)
        checkpoint = recovery.output(trainer)
        target = root / "model"; target.mkdir()
        steps = trainer.state.global_step
        export = {}
        if method == "sft_qlora":
            sample = validation[0]
            before = merge_probe(trainer.model, sample)
            adapter = root / "adapter"
            trainer.model.save_pretrained(adapter)
            del loaded, trainer
            gc.collect()
            torch.cuda.empty_cache()
            from peft import PeftModel
            base = model(source_path, "sft_full", params, AutoModelForCausalLM)
            loaded = PeftModel.from_pretrained(base, adapter).merge_and_unload(safe_merge=True)
            export = {"quantized_compute_dtype": str(model_dtype(params)),
                      "merge_comparison": compare_merge(before, merge_probe(loaded, sample))}
        elif method == "sft_lora":
            loaded = trainer.model.merge_and_unload()
        else:
            loaded = trainer.model
        loaded.save_pretrained(target, safe_serialization=True)
        tokenizer.save_pretrained(target)
        export["export_dtype"] = str(loaded.dtype)
        atomic_json(target / "training.json", {"parameters": params, "base_model_id": source["sha256"],
                    "effective_max_tokens": max_tokens, "export": export,
                    "preprocessing": {"train": train_stats, "validation": validation_stats},
                    "dataset_id": data["sha256"], "steps": steps, "runtime_image": value["resources"]["image"],
                    "initialization": "complete_state" if recovery.resume_path else
                        ("random_weights" if method == "pretrain" and not weights_only else "model_weights")})
        outputs = {"model": model_output(value, target, "text", "transformers-causal-lm-v1", quantization="none")}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        metadata = json.loads((Path(source_path) / "training.json").read_text(encoding="utf-8"))
        saved = metadata["parameters"]
        export_dtype = metadata.get("export", {}).get("export_dtype")
        precision = {"torch.bfloat16": "bf16", "torch.float32": "fp32"}.get(export_dtype)
        load_params = {**saved, "precision": precision or saved["precision"]}
        loaded = model(source_path, "sft_full", load_params)
        max_tokens = metadata.get("effective_max_tokens") or context_limit(loaded.config, tokenizer, saved.get("max_tokens"))
        split = params["split"]
        preference = saved["method"] == "dpo_full"
        test = dataset(data, split, saved, tokenizer, max_tokens, preference)
        arguments = {"output_dir": str(root / "evaluation"), "per_device_eval_batch_size": params["batch_size"],
                     "report_to": [], "use_cpu": False, "prediction_loss_only": True,
                     "bf16": load_params["precision"] == "bf16"}
        reference_metadata = {}
        if preference:
            from trl import DPOConfig, DPOTrainer
            if "base_model" not in value["inputs"]:
                raise ValueError("connect the original base model to check DPO preference pairs")
            reference = checked_input(value, "base_model")
            if reference["sha256"] != metadata["base_model_id"]:
                raise ValueError("DPO evaluation requires the original base model used during training")
            reference_model = model(reference["path"], "sft_full", saved)
            trainer = DPOTrainer(model=loaded, ref_model=reference_model, processing_class=tokenizer,
                                 args=DPOConfig(**arguments, max_length=max_tokens, truncation_mode="keep_start"),
                                 # TRL requires a training dataset at construction. This action only evaluates.
                                 train_dataset=test.select(range(1)), eval_dataset=test,
                                 callbacks=[trainer_callback(progress)])
            trainer.eval_dataset, stats = preference_rows(trainer.eval_dataset, split, max_tokens, len(test))
            metrics = preference_metrics(trainer)
            reference_metadata["base_model_id"] = reference["sha256"]
        else:
            test, stats = test
            trainer = Trainer(model=loaded, args=TrainingArguments(**arguments), eval_dataset=test,
                              processing_class=tokenizer, callbacks=[trainer_callback(progress)],
                              data_collator=DataCollatorForSeq2Seq(tokenizer, label_pad_token_id=-100))
            metrics = trainer.evaluate()
        if progress.should_stop():
            raise InterruptedError("language evaluation stopped")
        if not math.isfinite(metrics.get("eval_loss", math.nan)):
            raise ValueError("language evaluation did not return finite loss")
        metrics.update(stats, max_tokens=max_tokens)
        complete_targets = stats["empty_targets"] == 0
        result({"report": evaluation(value, source, data, split, metrics, load_verified=True,
                                     passed=complete_targets,
                                     acceptance_eligible=complete_targets and not source.get("profile_only", False),
                                     **reference_metadata)})


if __name__ == "__main__":
    main()

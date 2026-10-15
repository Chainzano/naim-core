"""Evaluate a causal text model or LoRA adapter on held-out text with CUDA."""
import json
import math
import time
from pathlib import Path


def run_job(job, progress):
    import torch
    from transformers import AutoModelForCausalLM, AutoTokenizer
    from runner import format_chat_messages
    if not torch.cuda.is_available():
        raise ValueError("text evaluation requires CUDA; CPU fallback is disabled")
    config = job["training_config"]
    tokenizer = AutoTokenizer.from_pretrained(job["base_model_path"], trust_remote_code=False)
    arguments = {"torch_dtype": torch.bfloat16, "trust_remote_code": False, "device_map": {"": 0}}
    if config.get("quantization") == "nf4":
        from transformers import BitsAndBytesConfig
        arguments["quantization_config"] = BitsAndBytesConfig(load_in_4bit=True)
    model = AutoModelForCausalLM.from_pretrained(job["base_model_path"], **arguments)
    if config.get("adapter_path"):
        from peft import PeftModel
        model = PeftModel.from_pretrained(model, config["adapter_path"])
    model.eval()
    loss_sum, tokens, examples, elapsed = 0.0, 0, 0, []
    with Path(job["dataset_source"]).open(encoding="utf-8") as source, torch.inference_mode():
        for line in source:
            if progress.should_stop():
                break
            row = json.loads(line)
            text = format_chat_messages(row["messages"], tokenizer) if "messages" in row else row["text"]
            encoded = tokenizer(text, return_tensors="pt", truncation=True, max_length=int(config.get("max_seq_length", 2048)))
            if encoded["input_ids"].shape[-1] < 2:
                continue
            encoded = {key: value.to("cuda") for key, value in encoded.items()}
            torch.cuda.synchronize()
            started = time.perf_counter()
            loss = model(**encoded, labels=encoded["input_ids"]).loss.item()
            torch.cuda.synchronize()
            elapsed.append(time.perf_counter() - started)
            if not math.isfinite(loss):
                raise ValueError("evaluation produced a non-finite loss")
            count = encoded["input_ids"].shape[-1] - 1
            loss_sum += loss * count
            tokens += count
            examples += 1
            if examples % 10 == 0:
                progress.emit("metrics", step=examples, eval_loss=loss_sum / tokens)
    if not tokens:
        raise ValueError("held-out dataset has no text tokens to evaluate")
    average = loss_sum / tokens
    result = {"loss": average, "perplexity": math.exp(average) if average < 700 else None,
              "examples": examples, "tokens": tokens, "elapsed_seconds": sum(elapsed),
              "latency_p50_seconds": sorted(elapsed)[len(elapsed) // 2],
              "complete": not bool(progress.stop_reason)}
    progress.emit("metrics", step=examples, eval_loss=average)
    progress.report("stopped" if progress.stop_reason else "completed", artifact_type="text_evaluation", evaluation=result)

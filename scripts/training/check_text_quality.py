"""Run offline CUDA text checks with PYTHONPATH set to runtime/training."""
import json
import os
from pathlib import Path
from tempfile import TemporaryDirectory
from unittest.mock import patch

from tokenizers import Tokenizer, models, pre_tokenizers
from transformers import LlamaConfig, LlamaForCausalLM, PreTrainedTokenizerFast, set_seed

from dataset_preparation import write_prepared
from executor_sdk import artifact
from executors import hf_text
from executors.acceptance import evaluate


def run(root, model_path, data_path, operation, parameters, base=None):
    value = {"operation": operation, "parameters": parameters, "output_root": str(root),
             "job_id": "text-gpu", "assignment_id": 1,
             "resources": {"image": "local-smoke-fixture", "gpu_ids": ["0"]},
             "inputs": {"model": artifact("model", model_path, format="transformers-causal-lm-v1"),
                        "dataset": artifact("dataset", data_path, format="naim-records-v1")}}
    if base:
        value["inputs"]["base_model"] = artifact("model", base, format="transformers-causal-lm-v1")
    with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(root), "NAIM_EXECUTOR_NODE": "fixture"}), \
            patch.object(hf_text, "request", return_value=value), patch.object(hf_text, "result") as result, \
            patch("executors.framework_support.emit"):
        hf_text.main()
        return result.call_args.args[0]


def main(work):
    root = Path(work)
    base = root / "base"
    cfg = LlamaConfig(vocab_size=16, hidden_size=32, intermediate_size=48, num_hidden_layers=1,
                      num_attention_heads=4, num_key_value_heads=2, max_position_embeddings=32,
                      bos_token_id=1, eos_token_id=2, pad_token_id=3, tie_word_embeddings=False)
    set_seed(42)
    LlamaForCausalLM(cfg).save_pretrained(base)
    vocab = {token: index for index, token in enumerate(
        ["[UNK]", "[BOS]", "[EOS]", "[PAD]", "user", "assistant", "question", "yes", "no", "okay"])}
    backend = Tokenizer(models.WordLevel(vocab, unk_token="[UNK]"))
    backend.pre_tokenizer = pre_tokenizers.Whitespace()
    tokenizer = PreTrainedTokenizerFast(tokenizer_object=backend, unk_token="[UNK]", bos_token="[BOS]",
                                       eos_token="[EOS]", pad_token="[PAD]", model_max_length=24)
    tokenizer.chat_template = "{% for m in messages %}{{ m.role }} {% if m.role == 'assistant' %}{% generation %}{{ m.content }} [EOS] {% endgeneration %}{% else %}{{ m.content }} {% endif %}{% endfor %}{% if add_generation_prompt %}assistant {% endif %}"
    tokenizer.save_pretrained(base)
    chat = lambda answer: {"messages": [{"role": "user", "content": "question"}, {"role": "assistant", "content": answer}]}
    preference = lambda chosen, rejected: {"prompt": "question ", "chosen": chosen, "rejected": rejected}
    for method, precision in (("sft_full", "fp32"), ("dpo_full", "fp32"), ("sft_qlora", "fp32"), ("sft_qlora", "bf16")):
        name = method + "_" + precision
        data = root / (name + "_data")
        rows = [preference("yes", "no"), preference("okay", "no"), preference("yes", "okay")] if method == "dpo_full" else [chat("yes"), chat("no"), chat("okay")]
        splits = {}
        for length, split in enumerate(("train", "validation", "test"), 1):
            splits[split] = json.loads(json.dumps(rows).replace("question", " ".join(["question"] * length)))
        fields = {key: key for key in rows[0]}
        metadata = write_prepared(splits, dict(field_mapping=fields, seed=42, validation_fraction=.1,
                                               test_fraction=.1), data, root)
        (data / "dataset.json").write_text(json.dumps(metadata))
        params = {"method": method, "precision": precision, "input_format": "messages", "seed": 42,
                  "max_steps": 1, "batch_size": 2, "learning_rate": .0003, "gradient_accumulation_steps": 1,
                  "checkpoint_steps": 1, "lora_rank": 4}
        trained = run(root / name, base, data, "train", params)
        path = Path(trained["model"]["path"])
        settings = json.loads((path / "training.json").read_text())
        assert settings["effective_max_tokens"] == 24, settings
        assert settings["preprocessing"]["train"]["scored_rows"] == 3, settings
        assert "checkpoint" in trained, trained
        if method == "sft_qlora":
            expected = "torch.float32" if precision == "fp32" else "torch.bfloat16"
            assert settings["export"]["export_dtype"] == expected, settings
            assert settings["export"]["merge_comparison"]["target_tokens"] == 2, settings
        report = run(root / (name + "_check"), path, data, "evaluate", {"split": "test", "batch_size": 2, "seed": 31415},
                     base=base if method == "dpo_full" else None)["report"]
        assert report["evaluation"]["scored_rows"] == 3 and report["passed"], report
        assert "eval_loss" in report["evaluation"], report
        if method == "dpo_full":
            assert "pair_accuracy" in report["evaluation"] and "pair_margin" in report["evaluation"], report
        decision = evaluate(trained["model"], {"quality": report, "device": report},
                            {"target_node": "fixture", "limits": [
                                {"input": "quality", "metric": "evaluation.eval_loss",
                                 "operator": "lte", "target": 10}]})
        assert decision["status"] == "accepted", decision
        if method == "dpo_full":
            # Reverse only the order of the two answers. A nonzero margin must change sign.
            for row in splits["test"]:
                row["chosen"], row["rejected"] = row["rejected"], row["chosen"]
            (data / "test.jsonl").write_text("".join(json.dumps(row) + "\n" for row in splits["test"]))
            reversed_report = run(root / "reversed", path, data, "evaluate",
                                  {"split": "test", "batch_size": 2, "seed": 31415}, base=base)["report"]
            assert report["evaluation"]["pair_margin"] * reversed_report["evaluation"]["pair_margin"] < 0
            for row in splits["test"]:
                row["rejected"] = row["chosen"]
            (data / "test.jsonl").write_text("".join(json.dumps(row) + "\n" for row in splits["test"]))
            tied = run(root / "tied", path, data, "evaluate", {"split": "test", "batch_size": 2, "seed": 31415},
                       base=base)["report"]
            assert abs(tied["evaluation"]["pair_margin"]) < 1e-6
        print("PASS", name, json.dumps({"export": settings["export"], "evaluation": report["evaluation"]}), flush=True)


if __name__ == "__main__":
    with TemporaryDirectory(prefix="naim-text-gpu-") as work:
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": work}):
            main(work)

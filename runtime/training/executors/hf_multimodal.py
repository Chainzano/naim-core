"""Use TRL's maintained visual SFT trainer and complete held-out loss checks."""
from group_optimizer import rank_seed
import gc
import json
from pathlib import Path

from artifact_transfer import safe_relative
from executor_sdk import request, result
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output, records
from executors.hf_text import model as load_model
from progress import atomic_json, trainer_callback


def dataset(package, split, processor, settings):
    from datasets import Dataset, Image, List
    rows = []
    def text(value, limit):
        if not isinstance(value, str) or not value.strip():
            raise ValueError("visual SFT needs nonempty questions and answers")
        tokens = processor.tokenizer(value, truncation=True, max_length=limit, add_special_tokens=False)["input_ids"]
        return processor.tokenizer.decode(tokens, skip_special_tokens=True)
    for row in records(package, split):
        asset = row["image"]
        relative = asset["path"] if isinstance(asset, dict) else asset
        image = Path(package["path"]) / safe_relative(relative)
        if not image.is_file(): raise ValueError("visual SFT image is missing")
        answer = row["answer"]
        if isinstance(answer, list):
            if not answer: raise ValueError("visual SFT answer list is empty")
            answer = answer[0]
        rows.append({"prompt": [{"role": "user", "content": [{"type": "image"}, {"type": "text", "text": text(row["question"], settings["question_tokens"])}]}],
                     "completion": [{"role": "assistant", "content": [{"type": "text", "text": text(answer, settings["answer_tokens"])}]}],
                     "images": [{"path": str(image)}]})
    if not rows: raise ValueError("visual SFT splits must be nonempty")
    return Dataset.from_list(rows).cast_column("images", List(Image()))


def main():
    import torch
    from transformers import AutoModelForImageTextToText, AutoProcessor, Trainer, TrainingArguments, set_seed
    from trl import SFTConfig, SFTTrainer
    from trl.trainer.sft_trainer import DataCollatorForVisionLanguageModeling
    value = request(); cuda(value)
    params = value["parameters"]; set_seed(params["seed"])
    source = checked_input(value, "model"); data = checked_input(value, "dataset")
    root = Path(value["output_root"])
    training = value["operation"] == "train"
    settings = params if training else json.loads((Path(source["path"]) / "training.json").read_text())["parameters"]
    processor = AutoProcessor.from_pretrained(source["path"], local_files_only=True, trust_remote_code=False,
        min_pixels=settings["min_image_pixels"], max_pixels=settings["max_image_pixels"])
    if settings["min_image_pixels"] > settings["max_image_pixels"]:
        raise ValueError("minimum image area must not exceed maximum image area")
    loaded = load_model(source["path"], settings["method"] if training else "sft_full", settings, AutoModelForImageTextToText)
    progress = FrameworkProgress(value)
    arguments = {"output_dir": str(root / "checkpoints"), "per_device_train_batch_size": params["batch_size"],
                 "per_device_eval_batch_size": params["batch_size"], "report_to": [], "logging_steps": 1,
                 "use_cpu": False, "bf16": settings["precision"] == "bf16", "seed": params["seed"], "data_seed": rank_seed(params["seed"]),
                 "prediction_loss_only": True, "remove_unused_columns": False}
    if training:
        arguments.update(max_steps=params["max_steps"], learning_rate=params["learning_rate"],
                         gradient_accumulation_steps=params["gradient_accumulation_steps"],
                         save_steps=params["checkpoint_steps"], save_total_limit=2)
    split = "validation" if training else params["split"]
    checked = dataset(data, split, processor, settings)
    if training:
        from training_checkpoint import TrainerCheckpoint
        recovery = TrainerCheckpoint(value, "transformers-multimodal")
        trainer = SFTTrainer(model=loaded, args=SFTConfig(**arguments, max_length=None, completion_only_loss=True),
                             processing_class=processor, train_dataset=dataset(data, "train", processor, settings),
                             eval_dataset=checked, callbacks=[trainer_callback(progress), recovery.callback()])
    else:
        trainer = Trainer(model=loaded, args=TrainingArguments(**arguments), processing_class=processor,
                          data_collator=DataCollatorForVisionLanguageModeling(processor=processor, completion_only_loss=True, max_length=None),
                          eval_dataset=checked, callbacks=[trainer_callback(progress)])
    if training:
        trainer.train(resume_from_checkpoint=recovery.resume_path)
        checkpoint = recovery.output(trainer)
        steps = trainer.state.global_step
        target = root / "model"; target.mkdir()
        if settings["method"] == "sft_qlora":
            adapter = root / "adapter"; trainer.model.save_pretrained(adapter)
            del trainer, loaded
            gc.collect(); torch.cuda.empty_cache()
            from peft import PeftModel
            base = load_model(source["path"], "sft_full", settings, AutoModelForImageTextToText)
            loaded = PeftModel.from_pretrained(base, adapter).merge_and_unload()
        elif settings["method"] == "sft_lora":
            loaded = trainer.model.merge_and_unload()
        loaded.save_pretrained(target, safe_serialization=True); processor.save_pretrained(target)
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": data["sha256"], "base_model_id": source["sha256"], "steps": steps})
        outputs = {"model": model_output(value, target, "multimodal", "transformers-image-text-v1", quantization="none")}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        measured = trainer.evaluate()
        if progress.should_stop(): raise InterruptedError("visual model evaluation stopped")
        measured.update(rows=len(checked), evaluation_type="answer_likelihood", question_tokens=settings["question_tokens"], answer_tokens=settings["answer_tokens"])
        result({"report": evaluation(value, source, data, split, measured, passed=True, load_verified=True)})


if __name__ == "__main__":
    main()

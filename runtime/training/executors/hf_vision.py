"""CUDA image classification with the Transformers Trainer."""
from group_optimizer import rank_seed
import json
from pathlib import Path

from artifact_transfer import safe_relative
from executor_sdk import request, result
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output, records
from progress import atomic_json, trainer_callback


def dataset(package, split, processor):
    from datasets import Dataset
    from PIL import Image
    data = Dataset.from_list(list(records(package, split)))
    if not len(data): raise ValueError("image training and evaluation splits must be nonempty")
    def transform(rows):
        images = []
        for row in rows["image"]:
            path = row["path"] if isinstance(row, dict) else row
            source = Path(package["path"]) / safe_relative(path)
            with Image.open(source) as image:
                images.append(image.convert("RGB"))
        return {**processor(images=images, return_tensors="pt"), "labels": rows["label"]}
    return data.with_transform(transform)


def collate(rows):
    import torch
    return {"pixel_values": torch.stack([row["pixel_values"] for row in rows]),
            "labels": torch.tensor([row["labels"] for row in rows], dtype=torch.long)}


def main():
    import numpy as np
    from transformers import AutoImageProcessor, AutoModelForImageClassification, Trainer, TrainingArguments, set_seed
    value = request(); cuda(value)
    params = value["parameters"]; set_seed(params["seed"])
    source = checked_input(value, "model"); data = checked_input(value, "dataset")
    root = Path(value["output_root"])
    processor = AutoImageProcessor.from_pretrained(source["path"], local_files_only=True, trust_remote_code=False)
    kwargs = {"local_files_only": True, "trust_remote_code": False}
    if value["operation"] == "train":
        kwargs.update(num_labels=params["num_classes"], ignore_mismatched_sizes=True)
    loaded = AutoModelForImageClassification.from_pretrained(source["path"], **kwargs).to("cuda:0")
    arguments = {"output_dir": str(root / "checkpoints"), "per_device_train_batch_size": params["batch_size"],
                 "per_device_eval_batch_size": params["batch_size"], "report_to": [], "use_cpu": False,
                 "remove_unused_columns": False, "logging_steps": 1, "seed": params["seed"], "data_seed": rank_seed(params["seed"])}
    if value["operation"] == "train":
        arguments.update(max_steps=params["max_steps"], learning_rate=params["learning_rate"],
                         save_steps=params["checkpoint_steps"], save_total_limit=2)
    progress = FrameworkProgress(value)
    from training_checkpoint import TrainerCheckpoint
    recovery = TrainerCheckpoint(value, "transformers-vision") if value["operation"] == "train" else None
    def metrics(value):
        logits = value.predictions[0] if isinstance(value.predictions, tuple) else value.predictions
        return {"accuracy": float(np.mean(logits.argmax(axis=-1) == value.label_ids))}
    split = "validation" if value["operation"] == "train" else params["split"]
    checked = dataset(data, split, processor)
    trainer = Trainer(model=loaded, args=TrainingArguments(**arguments),
                      train_dataset=dataset(data, "train", processor) if value["operation"] == "train" else None,
                      eval_dataset=checked, data_collator=collate, compute_metrics=metrics,
                      callbacks=[trainer_callback(progress)] + ([recovery.callback()] if recovery else []))
    if value["operation"] == "train":
        trainer.train(resume_from_checkpoint=recovery.resume_path)
        checkpoint = recovery.output(trainer)
        target = root / "model"; target.mkdir()
        trainer.model.save_pretrained(target, safe_serialization=True); processor.save_pretrained(target)
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": data["sha256"], "steps": trainer.state.global_step})
        outputs = {"model": model_output(value, target, "vision", "transformers-image-classification-v1", quantization="none")}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        measured = trainer.evaluate()
        if progress.should_stop(): raise InterruptedError("image evaluation stopped")
        measured["rows"] = len(checked)
        result({"report": evaluation(value, source, data, split, measured, passed=True, load_verified=True)})


if __name__ == "__main__":
    main()

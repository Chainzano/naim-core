"""CUDA sentence embedding fine-tuning and complete similarity checks."""
from group_optimizer import rank_seed
from pathlib import Path

from executor_sdk import emit, request, result, stopped
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output, records
from progress import atomic_json, trainer_callback


def main():
    import numpy as np
    from sentence_transformers import SentenceTransformer, SentenceTransformerTrainer, SentenceTransformerTrainingArguments
    from sentence_transformers.sentence_transformer.losses import CoSENTLoss
    from datasets import Dataset
    from transformers import set_seed
    value = request(); cuda(value)
    params = value["parameters"]; set_seed(params["seed"])
    source = checked_input(value, "model"); data = checked_input(value, "dataset")
    model = SentenceTransformer(source["path"], device="cuda:0", local_files_only=True, trust_remote_code=False)
    if model.device.type != "cuda": raise ValueError("embedding model did not use CUDA")
    root = Path(value["output_root"])
    if value["operation"] == "train":
        from training_checkpoint import TrainerCheckpoint
        recovery = TrainerCheckpoint(value, "sentence-transformers")
        def split(name):
            rows = list(records(data, name))
            if not rows: raise ValueError("embedding data splits must be nonempty")
            return Dataset.from_list([{key: row[key] for key in ["sentence1", "sentence2", "score"]} for row in rows]).rename_column("score", "label")
        trainer = SentenceTransformerTrainer(model=model,
            args=SentenceTransformerTrainingArguments(output_dir=str(root / "checkpoints"), max_steps=params["max_steps"],
                learning_rate=params["learning_rate"], per_device_train_batch_size=params["batch_size"],
                per_device_eval_batch_size=params["batch_size"], save_steps=params["checkpoint_steps"], save_total_limit=2,
                logging_steps=1, report_to=[], seed=params["seed"], data_seed=rank_seed(params["seed"]), use_cpu=False),
            train_dataset=split("train"), eval_dataset=split("validation"), loss=CoSENTLoss(model),
            callbacks=[trainer_callback(FrameworkProgress(value)), recovery.callback()])
        trainer.train(resume_from_checkpoint=recovery.resume_path)
        checkpoint = recovery.output(trainer)
        target = root / "model"; model.save_pretrained(target)
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": data["sha256"], "steps": trainer.state.global_step})
        outputs = {"model": model_output(value, target, "embeddings", "sentence-transformers-v1", quantization="none")}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        from scipy.stats import pearsonr, spearmanr
        rows = list(records(data, params["split"]))
        if len(rows) < 3: raise ValueError("similarity checks need at least three reference pairs")
        scores, labels = [], []
        for offset in range(0, len(rows), params["batch_size"]):
            if stopped(): raise InterruptedError("embedding evaluation stopped")
            batch = rows[offset:offset + params["batch_size"]]
            left = model.encode([row["sentence1"] for row in batch], normalize_embeddings=True, show_progress_bar=False)
            right = model.encode([row["sentence2"] for row in batch], normalize_embeddings=True, show_progress_bar=False)
            scores.extend((left * right).sum(axis=1).tolist()); labels.extend(row["score"] for row in batch)
            emit("metrics", processed_rows=len(scores), total_rows=len(rows))
        measured = {"pearson": float(pearsonr(scores, labels).statistic), "spearman": float(spearmanr(scores, labels).statistic), "rows": len(rows)}
        if not all(np.isfinite(item) for item in measured.values()): raise ValueError("similarity metrics are undefined; check the reference pairs")
        result({"report": evaluation(value, source, data, params["split"], measured, passed=True, load_verified=True)})


if __name__ == "__main__":
    main()

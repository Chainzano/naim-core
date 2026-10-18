"""CUDA XGBoost training and full-split checks for numeric tables."""
import json
from pathlib import Path
import time

from executor_sdk import emit, request, result, stopped
from executors.framework_support import checked_input, cuda, evaluation, model_output, records
from progress import atomic_json


def matrix(dataset, split, params):
    import cupy as cp
    import numpy as np
    import xgboost as xgb
    if params["label_column"] in params["feature_columns"]:
        raise ValueError("the target column must not be an input feature")
    rows = list(records(dataset, split))
    features = np.asarray([[row[key] for key in params["feature_columns"]] for row in rows], dtype="float32")
    labels = np.asarray([row[params["label_column"]] for row in rows], dtype="float32") - params.get("label_offset", 0)
    if not len(rows) or np.isinf(features).any() or not np.isfinite(labels).all():
        raise ValueError("tabular checks need nonempty numeric features and finite target labels")
    if params["task"] == "classification" and (np.any(labels != np.floor(labels)) or labels.min() < 0 or labels.max() >= params["num_classes"]):
        raise ValueError("class labels must be integers from zero through class count minus one")
    return xgb.DMatrix(cp.asarray(features), label=cp.asarray(labels)), labels


def main():
    import numpy as np
    import xgboost as xgb
    value = request(); cuda(value)
    if not xgb.build_info().get("USE_CUDA"):
        raise ValueError("the XGBoost runtime must include CUDA support")
    params = value["parameters"]
    dataset = checked_input(value, "dataset")
    root = Path(value["output_root"])
    if value["operation"] == "train":
        from tabular_checkpoint import TabularCheckpoint
        recovery = TabularCheckpoint(value)
        previous = recovery.restore()
        initial_step = previous.num_boosted_rounds() if previous is not None else 0
        if initial_step >= params["max_steps"]:
            raise ValueError("this checkpoint has already reached the configured round limit")
        train, _ = matrix(dataset, "train", params)
        validation, _ = matrix(dataset, "validation", params)
        if params["task"] == "classification":
            objective = "multi:softprob"
            extra = {"num_class": params["num_classes"], "eval_metric": "mlogloss"}
        else:
            objective, extra = "reg:squarederror", {"eval_metric": "rmse"}
        class Progress(xgb.callback.TrainingCallback):
            def after_iteration(self, model, epoch, history):
                step = model.num_boosted_rounds()
                emit("metrics", step=step, **{f"{split}_{key}": values[-1] for split, row in history.items() for key, values in row.items()})
                stop = stopped()
                if step % params["checkpoint_steps"] == 0 or stop or step == params["max_steps"]:
                    recovery.save(model)
                return stop
        booster = xgb.train({"device": "cuda:0", "tree_method": "hist", "objective": objective,
                             "eta": params["learning_rate"], "max_depth": params["max_depth"], "seed": params["seed"], **extra},
                            train, num_boost_round=params["max_steps"] - initial_step, xgb_model=previous,
                            evals=[(validation, "validation")], callbacks=[Progress()], verbose_eval=False)
        config = json.loads(booster.save_config())
        if not config["learner"]["generic_param"]["device"].startswith("cuda"):
            raise ValueError("XGBoost did not use CUDA")
        target = root / "model"; target.mkdir()
        booster.save_model(target / "model.ubj")
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": dataset["sha256"], "steps": booster.num_boosted_rounds(), "device": "cuda:0"})
        outputs = {"model": model_output(value, target, "tabular", "xgboost-v1", quantization="none")}
        checkpoint = recovery.output(booster)
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        model = checked_input(value, "model")
        settings = json.loads((Path(model["path"]) / "training.json").read_text())["parameters"]
        data, labels = matrix(dataset, params["split"], settings)
        booster = xgb.Booster(); booster.load_model(Path(model["path"]) / "model.ubj")
        booster.set_param({"device": "cuda:0"})
        started = time.perf_counter(); predictions = booster.predict(data)
        import cupy as cp
        cp.cuda.get_current_stream().synchronize()
        elapsed = time.perf_counter() - started
        if settings["task"] == "classification":
            metric = {"accuracy": float((predictions.argmax(axis=1) == labels).mean())}
        else:
            metric = {"rmse": float(np.sqrt(((predictions - labels) ** 2).mean()))}
        metric.update({"rows": len(labels), "elapsed_seconds": elapsed, "rows_per_second": len(labels) / max(elapsed, 1e-9)})
        result({"report": evaluation(value, model, dataset, params["split"], metric, load_verified=True, passed=True)})


if __name__ == "__main__":
    main()

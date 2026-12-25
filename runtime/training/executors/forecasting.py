"""CUDA Chronos-2 updates and full chronological rolling-origin checks."""
from group_optimizer import rank_seed
import json
from pathlib import Path

from executor_sdk import emit, request, result, stopped
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output, records
from progress import atomic_json, trainer_callback


def frames(package, frequency):
    import numpy as np
    import pandas as pd
    result = {}
    for split in ["train", "validation", "test"]:
        frame = pd.DataFrame(list(records(package, split)))
        if frame.empty or not {"item_id", "timestamp", "target"}.issubset(frame):
            raise ValueError("forecast splits need item_id, timestamp and target columns")
        frame = frame[["item_id", "timestamp", "target"]].copy()
        frame["timestamp"] = pd.to_datetime(frame["timestamp"], utc=True).dt.tz_localize(None)
        frame["target"] = pd.to_numeric(frame["target"])
        if not np.isfinite(frame["target"]).all() or frame.duplicated(["item_id", "timestamp"]).any():
            raise ValueError("forecast targets must be finite with unique item and time pairs")
        result[split] = frame.sort_values(["item_id", "timestamp"])
    for name in ["validation", "test"]:
        before = result["train"] if name == "validation" else pd.concat([result["train"], result["validation"]])
        for item, group in result[name].groupby("item_id"):
            history = before[before["item_id"] == item]
            if len(history) < 3 or history["timestamp"].max() >= group["timestamp"].min():
                raise ValueError("forecast splits need independent chronological history for each item")
    for _, group in pd.concat(result.values()).groupby("item_id"):
        times = group.sort_values("timestamp")["timestamp"].reset_index(drop=True)
        expected = pd.date_range(start=times.iloc[0], periods=len(times), freq=frequency)
        if list(times) != list(expected):
            raise ValueError("forecast timestamps must form a regular series with the selected frequency")
    return result


def main():
    import numpy as np
    import pandas as pd
    from chronos import Chronos2Pipeline
    from transformers import set_seed
    value = request(); cuda(value)
    params = value["parameters"]; set_seed(params["seed"])
    source = checked_input(value, "model"); package = checked_input(value, "dataset")
    root = Path(value["output_root"])
    if value["operation"] == "train":
        settings = params
    else:
        settings = json.loads((Path(source["path"]) / "training.json").read_text())["parameters"]
    data = frames(package, settings["frequency"])
    model = Chronos2Pipeline.from_pretrained(source["path"], device_map="cuda:0", local_files_only=True)
    if model.model.device.type != "cuda": raise ValueError("forecast model did not use CUDA")
    if value["operation"] == "train":
        horizon = params["prediction_length"]
        def inputs(name):
            groups = [group["target"].to_numpy(dtype="float32") for _, group in data[name].groupby("item_id")]
            if any(len(group) < 2 * horizon for group in groups):
                raise ValueError("each forecast training and development series needs at least two prediction horizons")
            return [{"target": group} for group in groups]
        from chronos_checkpoint import ChronosCheckpoint, components
        recovery = ChronosCheckpoint(value)
        dataset_class, trainer_class = components(value, recovery)
        model.fit(inputs=inputs("train"), validation_inputs=inputs("validation"),
                  prediction_length=horizon, finetune_mode=params["method"],
                  context_length=params["context_length"], learning_rate=params["learning_rate"],
                  num_steps=params["max_steps"], batch_size=params["batch_size"],
                  output_dir=root / "checkpoints", finetuned_ckpt_name="fitted",
                  callbacks=[trainer_callback(FrameworkProgress(value)), recovery.callback()], logging_steps=1, report_to=[],
                  save_strategy="steps", save_steps=params["checkpoint_steps"],
                  eval_steps=params["checkpoint_steps"], save_total_limit=2, use_cpu=False,
                  save_only_model=False, load_best_model_at_end=False, metric_for_best_model=None,
                  ignore_data_skip=True, seed=rank_seed(params["seed"]),
                  resume_from_checkpoint=recovery.resume_path,
                  trainer_class=trainer_class, dataset_class=dataset_class)
        checkpoint = recovery.output(recovery.trainer)
        # The public loader merges a LoRA checkpoint into its base before
        # export. The saved package does not depend on a worker cache path.
        completed = Chronos2Pipeline.from_pretrained(root / "checkpoints/fitted", device_map="cuda:0", local_files_only=True)
        target = root / "model"; completed.save_pretrained(target)
        atomic_json(target / "training.json", {"parameters": params, "dataset_id": package["sha256"]})
        outputs = {"model": model_output(value, target, "time_series", "chronos2-v1", quantization="none")}
        if checkpoint: outputs["checkpoint"] = checkpoint
        result(outputs)
    else:
        split = params["split"]
        history = data["train"] if split == "validation" else pd.concat([data["train"], data["validation"]])
        total, errors = len(data[split]), []
        for item, group in data[split].groupby("item_id"):
            past = history[history["item_id"] == item].copy()
            for offset in range(0, len(group), settings["prediction_length"]):
                if stopped(): raise InterruptedError("forecast evaluation stopped")
                expected = group.iloc[offset:offset + settings["prediction_length"]]
                predicted = model.predict_df(past, prediction_length=len(expected), quantile_levels=[.5],
                                              batch_size=params["batch_size"], context_length=settings["context_length"],
                                              freq=settings["frequency"])
                joined = expected.merge(predicted, on=["item_id", "timestamp"], validate="one_to_one")
                if len(joined) != len(expected): raise ValueError("forecast timestamps differ from held-out targets")
                predicted_values = joined["predictions"].to_numpy()
                if not np.isfinite(predicted_values).all(): raise ValueError("forecast produced nonfinite predictions")
                actual = joined["target"].to_numpy()
                errors.extend((predicted_values - actual).tolist())
                past = pd.concat([past, expected])
                emit("metrics", processed_rows=len(errors), total_rows=total, phase="rolling-origin-evaluation")
        if len(errors) != total: raise ValueError("forecast check did not cover every held-out target")
        error = np.asarray(errors)
        measured = {"mae": float(np.abs(error).mean()), "rmse": float(np.sqrt((error ** 2).mean())), "rows": total,
                    "prediction_length": settings["prediction_length"], "strategy": "rolling_origin"}
        result({"report": evaluation(value, source, package, split, measured, passed=True, load_verified=True)})


if __name__ == "__main__":
    main()

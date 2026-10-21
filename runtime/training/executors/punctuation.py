"""Punctuation preparation, training and checks through the executor protocol."""
from pathlib import Path

from executor_sdk import request, result, artifact
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output
from progress import atomic_json
from punctuation_workflow import DATA_FORMAT, FORMAT


def main():
    value = request(); progress = FrameworkProgress(value)
    root = Path(value["output_root"])
    operation = value["operation"]
    if operation == "punctuation_data":
        from punctuation_workflow import prepare_data
        target = root / "dataset"
        quality = prepare_data(value["parameters"], target, progress)
        result({"dataset": artifact("dataset", target, format=DATA_FORMAT,
                                    splits={k: v["rows"] for k, v in quality["splits"].items()}, quality=quality)})
    elif operation == "punctuation_transfer":
        from punctuation_workflow import transfer_head
        reader, reference = checked_input(value, "reader"), checked_input(value, "reference")
        target = root / "model"
        proof = transfer_head(reader["path"], reference["path"], target, progress)
        result({"model": artifact("model", target, format=FORMAT, family="stt", complete=True, transfer=proof)})
    elif operation == "punctuation_attach":
        from punctuation_workflow import attach_head
        reader, component = checked_input(value, "reader"), checked_input(value, "model")
        target = root / "model"
        attach_head(reader["path"], component["path"], target, progress)
        result({"model": artifact("model", target, format="gemma-audio-reader-v1", family="stt", complete=True,
                                  reader_source_id=reader["sha256"], punctuation_source_id=component["sha256"])})
    else:
        device = cuda(value)
        data, model = checked_input(value, "dataset"), checked_input(value, "model")
        if operation == "punctuation_train":
            from punctuation_workflow import train
            target = root / "model"
            trained = train(model["path"], data["path"], target, value["parameters"], progress)
            result({"model": model_output(value, target, "stt", FORMAT, complete=True,
                                           dataset_manifest_sha256=data["sha256"], training=trained)})
        elif operation == "punctuation_evaluate":
            from punctuation_workflow import evaluate
            split = value["parameters"].get("split", "test")
            measured = evaluate(model["path"], data["path"], split, device, progress)
            if "baseline" in value["inputs"]:
                baseline = value["inputs"]["baseline"]
                if not baseline.get("complete") or baseline.get("dataset_manifest_sha256") != data["sha256"] or baseline.get("split") != split:
                    raise ValueError("punctuation baseline must be complete and use the same data and split")
                measured["changes"] = {}
                for group, current in measured["sources"].items():
                    previous = baseline["evaluation"]["sources"][group]
                    measured["changes"][group] = {
                        "comma_f1": current["punctuation"]["comma"]["f1"] - previous["punctuation"]["comma"]["f1"],
                        "period_f1": current["punctuation"]["period"]["f1"] - previous["punctuation"]["period"]["f1"],
                        "case_macro_f1": current["case_macro_f1"] - previous["case_macro_f1"]}
            atomic_json(root / "evaluation.json", measured)
            result({"report": evaluation(value, model, data, split, measured,
                                          passed=True, load_verified=True, scope="punctuation_on_gold_text")})
        else:
            raise ValueError("unsupported punctuation operation")


if __name__ == "__main__": main()

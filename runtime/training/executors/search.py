"""Bounded Optuna trials with immutable study versions between graph actions."""
import copy
import hashlib
import json
import math
from pathlib import Path

from executor_sdk import artifact, emit, request, result
from progress import atomic_json


def pointer(document, path):
    keys = path[1:].split("/") if path.startswith("/") else path.split(".")
    value = document
    for key in keys:
        key = key.replace("~1", "/").replace("~0", "~")
        value = value[int(key)] if isinstance(value, list) else value[key]
    return value


def policy(parameters):
    value = {key: parameters[key] for key in ["space", "direction", "metric", "max_trials", "seed", "constraints"]}
    digest = hashlib.sha256(json.dumps(value, sort_keys=True, allow_nan=False).encode()).hexdigest()
    return value, digest


def distributions(space):
    import optuna
    if not space or len(space) > 32: raise ValueError("select between one and 32 search parameters")
    values = {}
    for key, specification in space.items():
        if specification["type"] == "categorical":
            values[key] = optuna.distributions.CategoricalDistribution(specification["choices"])
        elif specification["type"] == "int":
            values[key] = optuna.distributions.IntDistribution(specification["low"], specification["high"],
                log=specification.get("log", False), step=specification.get("step", 1))
        elif specification["type"] == "float":
            values[key] = optuna.distributions.FloatDistribution(specification["low"], specification["high"],
                log=specification.get("log", False), step=specification.get("step"))
        else: raise ValueError("unsupported search distribution")
    return values


def require_current_study(study):
    if study.get("schema_version") != 2:
        raise ValueError("start a new search to verify trial eligibility")


def ask(parameters, previous=None):
    import optuna
    specification, digest = policy(parameters)
    study_data = copy.deepcopy(previous) if previous else {"schema_version":2, "policy":specification, "policy_sha256":digest, "trials":[]}
    require_current_study(study_data)
    if study_data["policy_sha256"] != digest or study_data["policy"] != specification:
        raise ValueError("search limits cannot change between trial versions")
    if study_data.get("pending") is not None: raise ValueError("finish the pending trial before asking for another")
    if len(study_data["trials"]) >= parameters["max_trials"]: raise ValueError("the declared trial limit is exhausted")
    bounds = distributions(parameters["space"])
    sampler = optuna.samplers.TPESampler(seed=parameters["seed"] + len(study_data["trials"]))
    study = optuna.create_study(direction=parameters["direction"], sampler=sampler)
    for record in study_data["trials"]:
        state = optuna.trial.TrialState.COMPLETE if record["eligible"] else optuna.trial.TrialState.FAIL
        study.add_trial(optuna.trial.create_trial(params=record["parameters"], distributions=bounds,
            value=record["value"] if record["eligible"] else None, state=state))
    trial = study.ask(fixed_distributions=bounds)
    study_data["pending"] = {"number":len(study_data["trials"]), "parameters":trial.params}
    return study_data


def tell(study, candidate):
    require_current_study(study)
    value = copy.deepcopy(study)
    pending = value.pop("pending", None)
    if pending is None: raise ValueError("the study has no pending trial")
    if candidate.get("split") != "validation" or not candidate.get("complete"):
        raise ValueError("select a complete development result; held-out tests cannot select trials")
    if not candidate.get("workflow_stage_id") or not candidate.get("workflow_result_id"):
        raise ValueError("connect a saved graph result with its immutable result identity")
    dataset = candidate.get("dataset_manifest_sha256", candidate.get("dataset_id"))
    if not dataset: raise ValueError("connect a versioned development dataset identity")
    if value["trials"] and any(row["dataset_id"] != dataset for row in value["trials"]):
        raise ValueError("all trials must use the same development dataset version")
    measured = pointer(candidate, value["policy"]["metric"])
    if isinstance(measured, bool) or not isinstance(measured, (float, int)) or not math.isfinite(measured):
        raise ValueError("the selection metric must be finite and numeric")
    eligible = (candidate.get("passed", True) is True
                and candidate.get("acceptance_eligible", True) is True
                and not candidate.get("profile_only", False)
                and candidate.get("calibration", {}).get("eligible", True) is True)
    checked = []
    for constraint in value["policy"]["constraints"]:
        actual = pointer(candidate, constraint["metric"])
        target = constraint["value"]
        operation = constraint["operator"]
        if operation == "eq": passed = actual == target and type(actual) is type(target)
        else:
            if isinstance(actual, bool) or not isinstance(actual, (float,int)) or not math.isfinite(actual):
                raise ValueError("a numeric acceptance constraint has no finite measured value")
            passed = actual <= target if operation == "lte" else actual >= target
        eligible &= passed
        checked.append({**constraint, "actual":actual, "passed":passed})
    value["trials"].append({**pending, "value":measured, "eligible":eligible, "checks":checked,
        "source_stage_id":candidate["workflow_stage_id"], "source_result_id":candidate["workflow_result_id"],
        "source_handle":candidate.get("workflow_output_key", "output"),
        "candidate_id":candidate.get("sha256"), "dataset_id":candidate.get("dataset_manifest_sha256", candidate.get("dataset_id"))})
    return value


def best(study, baseline=None):
    require_current_study(study)
    if study.get("pending") is not None: raise ValueError("finish every pending trial before selection")
    eligible = [record for record in study["trials"] if record["eligible"]]
    if baseline is not None:
        reference = copy.deepcopy(study)
        reference["pending"] = {"number":-1,"parameters":{}}
        retained = tell(reference, baseline)["trials"][-1]
        retained["baseline"] = True
        if retained["eligible"]: eligible.append(retained)
    if not eligible: raise ValueError("no candidate passed the declared development constraints")
    choose = min if study["policy"]["direction"] == "minimize" else max
    return choose(eligible, key=lambda record: record["value"])


def main():
    value = request(); inputs = value["inputs"]; operation = value["operation"]
    root = Path(value["output_root"])
    if "study" in inputs:
        from artifact_transfer import verify
        verify(inputs["study"])
    previous = json.loads(Path(inputs["study"]["path"]).read_text()) if "study" in inputs else None
    if operation == "ask":
        study = ask(value["parameters"], previous)
        atomic_json(root / "study.json", study)
        result({"study":artifact("study", root / "study.json"),
                "parameters":{"kind":"parameters", "parameters":study["pending"]["parameters"], "policy_sha256":study["policy_sha256"]}})
    elif operation == "tell":
        study = tell(previous, inputs["candidate"])
        atomic_json(root / "study.json", study)
        record = study["trials"][-1]
        emit("metrics", trial=record["number"], objective=record["value"], eligible=record["eligible"])
        result({"study":artifact("study", root / "study.json"), "report":{"kind":"report", "complete":True, **record}})
    elif operation == "best":
        winner = best(previous, inputs.get("baseline"))
        result({"selection":{"kind":"report", "complete":True, "passed":True, "metric":previous["policy"]["metric"], **winner}})
    else: raise ValueError("unsupported search action")


if __name__ == "__main__": main()

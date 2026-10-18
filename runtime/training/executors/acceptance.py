"""Evaluate explicit acceptance limits against complete exact-model reports."""
import hashlib
import json
import math

from executors.search import pointer


def evaluate(model, reports, policy):
    model_id = model.get("sha256")
    if not model_id:
        raise ValueError("acceptance needs a checked model package")
    for name, report in reports.items():
        if not report.get("complete"):
            raise ValueError("acceptance report is incomplete: " + name)
        candidate = report.get("candidate_id")
        evaluated = report.get("evaluated_model_result_id")
        if ((not candidate and not evaluated) or (candidate and candidate != model_id)
                or (evaluated and evaluated != model.get("workflow_result_id"))):
            raise ValueError("acceptance report describes different model weights: " + name)
    checks, reasons = [], []
    if model.get("profile_only"):
        reasons.append("The model is a resource profile, not a final training result.")
    limits = policy["limits"]
    if not limits:
        raise ValueError("declare at least one measured model acceptance limit")
    if not any(limit["input"] in {"quality", "additional_quality"} for limit in limits):
        raise ValueError("declare at least one measured quality acceptance limit")
    for limit in limits:
        report = reports[limit["input"]]
        actual = pointer(report, limit["metric"])
        target = limit["target"]
        if any(isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) for value in [actual, target]):
            raise ValueError("acceptance metrics and targets must be finite numbers")
        if limit["operator"] not in {"lte", "gte"}:
            raise ValueError("acceptance needs a supported limit operator")
        passed = actual <= target if limit["operator"] == "lte" else actual >= target
        checks.append({**limit, "actual": actual, "passed": passed})
        if not passed:
            reasons.append(f"{limit['input']} · {limit['metric']}: {actual} did not meet {limit['operator']} {target}.")
    for name, report in reports.items():
        if report.get("acceptance_eligible") is False:
            reasons.append("The " + name + " report is a resource profile, not a final acceptance check.")
        if report.get("passed") is False:
            reasons.append("The completed " + name + " check did not pass.")
    device = reports.get("device", {})
    loaded = device.get("load_verified") is True and device.get("passed") is True
    if not loaded:
        reasons.append("Target model loading has not passed verification.")
    policy_sha = hashlib.sha256(json.dumps(policy, sort_keys=True, allow_nan=False).encode()).hexdigest()
    return {"kind": "report", "complete": True, "passed": not reasons, "candidate_id": model_id,
            "load_verified": loaded, "status": "experimental" if reasons else "accepted",
            "automatic_selection_eligible": not reasons, "reasons": reasons,
            "policy": policy, "policy_sha256": policy_sha, "checks": checks,
            "evidence": {name: report for name, report in reports.items()}}


def main():
    from executor_sdk import request, result
    value = request()
    inputs = value["inputs"]
    result({"checks": evaluate(inputs["model"], {key: item for key, item in inputs.items() if key != "model"}, value["parameters"])})


if __name__ == "__main__":
    main()

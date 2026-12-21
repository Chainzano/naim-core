"""Select saved model results from complete development reports and limits."""
import math

from executors.search import pointer


def measurement(document, path):
    try:
        return pointer(document, path)
    except (KeyError, IndexError, TypeError, ValueError) as error:
        raise ValueError("a required development measurement is missing: " + path) from error


def numeric(value):
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise ValueError("selection requires finite measured numbers")
    return value


def select(candidates, devices, policy):
    if not candidates:
        raise ValueError("selection needs at least one completed development candidate")
    measured, dataset = [], None
    for candidate in candidates:
        if not candidate.get("complete") or candidate.get("split") != "validation":
            raise ValueError("model selection requires complete development checks")
        current = candidate.get("dataset_manifest_sha256")
        if not current or (dataset is not None and dataset != current):
            raise ValueError("model candidates use different development datasets")
        dataset = current
        origin = candidate.get("model_source")
        if not origin or not origin.get("source_stage_id") or not origin.get("source_result_id") or not candidate.get("candidate_id"):
            raise ValueError("model selection needs the exact saved model result")
        matches = [report for report in devices if report.get("candidate_id") == candidate["candidate_id"]]
        if len(matches) > 1:
            raise ValueError("connect one device report per candidate")
        device = matches[0] if matches else {}
        if device and (not device.get("complete") or device.get("load_verified") is not True):
            raise ValueError("device selection evidence is incomplete")
        view = {**candidate, "device": device}
        checks = []
        for limit in policy["constraints"]:
            actual = measurement(view, limit["metric"])
            expected = limit["value"]
            if limit["operator"] == "eq":
                passed = type(actual) is type(expected) and actual == expected
            elif limit["operator"] == "lte":
                passed = numeric(actual) <= numeric(expected)
            elif limit["operator"] == "gte":
                passed = numeric(actual) >= numeric(expected)
            else:
                raise ValueError("unsupported development constraint")
            checks.append({**limit, "actual": actual, "passed": passed})
        eligible = (all(check["passed"] for check in checks) and candidate.get("passed") is True
                    and candidate.get("acceptance_eligible") is not False and not candidate.get("profile_only")
                    and (not device or (device.get("passed") is True
                        and device.get("acceptance_eligible") is not False
                        and not device.get("profile_only"))))
        measured.append({**origin, "candidate_id": candidate["candidate_id"],
            "value": numeric(measurement(view, policy["metric"])), "eligible": eligible,
            "tie_breaker": numeric(measurement(view, policy["tie_breaker"])) if policy.get("tie_breaker") else 0,
            "checks": checks})
    eligible = [row for row in measured if row["eligible"]]
    if not eligible:
        raise ValueError("no model passed the declared development constraints")
    if policy["direction"] not in {"minimize", "maximize"}:
        raise ValueError("unsupported selection direction")
    winner = min(eligible, key=lambda row: ((row["value"] if policy["direction"] == "minimize" else -row["value"]),
                                          row["tie_breaker"], row["candidate_id"]))
    return {"kind": "report", "complete": True, "passed": True, **winner,
            "dataset_manifest_sha256": dataset, "split": "validation", "policy": policy, "candidates": measured}


def main():
    from executor_sdk import request, result
    value = request()
    result({"selection": select(value["inputs"]["candidates"], value["inputs"].get("devices", []), value["parameters"])})


if __name__ == "__main__":
    main()

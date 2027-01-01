#!/usr/bin/env python3
"""Summarize Controller scheduling and Infer forecast events from captured logs."""

import argparse
from collections import Counter, defaultdict
import fileinput
import json
import math


PREFIXES = ("[naim-scheduling] ", "[naim-infer] forecast ")


def events(lines):
    for line in lines:
        for prefix in PREFIXES:
            _, found, payload = line.partition(prefix)
            if not found:
                continue
            try:
                event = json.loads(payload)
            except json.JSONDecodeError:
                break
            if isinstance(event, dict):
                if prefix == PREFIXES[1]:
                    event.setdefault("event", "forecast")
                yield event
            break


def number(event, field):
    value = event.get(field)
    if type(value) not in (int, float) or not math.isfinite(value) or value < 0:
        return None
    return value


def distribution(values):
    if not values:
        return {"samples": 0}
    ordered = sorted(values)
    result = {"samples": len(ordered)}
    for percentile in (50, 95, 99):
        result[f"p{percentile}"] = ordered[math.ceil(len(ordered) * percentile / 100) - 1]
    result["mean"] = round(sum(ordered) / len(ordered), 2)
    return result


def summarize(records):
    timings = defaultdict(lambda: defaultdict(list))
    outcomes = defaultdict(Counter)
    blockers = Counter()
    baselines = defaultdict(Counter)
    for event in records:
        workload = event.get("workload") or event.get("request_class") or "unknown"
        if event.get("engine"):
            workload = f"{workload}/{event['engine']}"
        outcome = event.get("decision") or event.get("outcome") or "unknown"
        stage = event.get("event") or "unknown"
        outcomes[workload][f"{stage}/{outcome}"] += 1
        for field in ("queue_wait_ms", "decision_ms"):
            value = number(event, field)
            if value is not None:
                timings[workload][field].append(value)
        actual = number(event, "actual_finish_ms")
        status = event.get("status")
        success = type(status) is int and 200 <= status < 300
        if actual is not None and success:
            timings[workload]["finish_ms"].append(actual)
        if success:
            for stage in ("first", "finish"):
                predicted = number(event, f"predicted_{stage}_ms")
                observed = number(event, f"actual_{stage}_ms")
                if predicted is None or observed is None:
                    continue
                error = observed - predicted
                timings[workload][f"{stage}_signed_error_ms"].append(error)
                timings[workload][f"{stage}_absolute_error_ms"].append(abs(error))
        if outcome in ("blocked", "no_candidate", "claim_failed", "denied", "rejected"):
            blockers["observed"] += 1
            # A replay or a controlled shadow comparison must use the same
            # request, generation, timestamp and policy. A later successful
            # retry supplies no verdict for the earlier decision.
            verdict = event.get("same_snapshot_eligible")
            if type(verdict) is bool:
                blockers["verified"] += 1
                if verdict:
                    blockers["false"] += 1
            baseline = event.get("baseline_policy")
            baseline_eligible = event.get("baseline_eligible")
            if isinstance(baseline, str) and type(baseline_eligible) is bool:
                baselines[baseline]["verified"] += 1
                if baseline_eligible and verdict is False:
                    baselines[baseline]["new_policy_only_blocks"] += 1
    verified = blockers["verified"]
    return {
        "workloads": {
            workload: {
                "outcomes": outcomes[workload],
                "timings_ms": {
                    field: distribution(values)
                    for field, values in sorted(timings[workload].items())
                },
            }
            for workload in sorted(outcomes)
        },
        "baseline_comparisons": dict(sorted(baselines.items())),
        "blocked_decisions": {
            "observed": blockers["observed"],
            "verified": verified,
            "unverified": blockers["observed"] - verified,
            "false": blockers["false"],
            "false_rate_among_verified": blockers["false"] / verified if verified else None,
        },
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", nargs="*", help="Captured log files. Read stdin when omitted.")
    arguments = parser.parse_args()
    with fileinput.input(arguments.logs or ("-",)) as lines:
        print(json.dumps(summarize(events(lines)), indent=2, sort_keys=True))


if __name__ == "__main__":
    main()

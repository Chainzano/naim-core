"""Check the report against mixed forecast, admission, and queue event records."""

import json
from pathlib import Path
import subprocess
import sys
import unittest


REPORT = Path(__file__).resolve().parents[1] / "scripts" / "benchmarks" / "scheduling-report.py"


class SchedulingReportTest(unittest.TestCase):
    def test_forecast_and_replay_are_reported_separately(self):
        records = [
            ("[naim-infer] forecast", {
                "decision": "routed", "workload": "chat", "engine": "llama.cpp",
                "status": 200, "predicted_first_ms": 25, "actual_first_ms": 22,
                "predicted_finish_ms": 50, "actual_finish_ms": 65,
            }),
            ("[naim-infer] forecast", {
                "decision": "shadow", "workload": "chat", "engine": "llama.cpp",
                "status": 200, "predicted_first_ms": 25,
            }),
            ("[naim-scheduling]", {
                "event": "queue", "outcome": "blocked", "request_class": "interactive",
                "decision_ms": 0.125, "queue_wait_ms": 50, "same_snapshot_eligible": False,
                "baseline_eligible": True, "baseline_policy": "queue_without_cross_plane_fairness",
            }),
            ("[naim-scheduling]", {
                "event": "queue", "outcome": "blocked", "request_class": "interactive",
                "decision_ms": 0.25, "queue_wait_ms": 60, "same_snapshot_eligible": True,
                "baseline_eligible": True, "baseline_policy": "queue_without_cross_plane_fairness",
            }),
            ("[naim-infer] forecast", {"decision": "no_candidate", "workload": "embedding"}),
        ]
        lines = [f"log metadata {prefix} {json.dumps(record)}" for prefix, record in records]
        result = subprocess.run(
            [sys.executable, "-I", str(REPORT)],
            input="\n".join(lines + ["[naim-scheduling] {broken"]),
            text=True,
            capture_output=True,
            check=True,
        )
        report = json.loads(result.stdout)
        self.assertEqual(report["blocked_decisions"], {
            "observed": 3, "verified": 2, "unverified": 1, "false": 1,
            "false_rate_among_verified": 0.5,
        })
        self.assertEqual(report["baseline_comparisons"]["queue_without_cross_plane_fairness"], {
            "verified": 2, "new_policy_only_blocks": 1,
        })
        forecast = report["workloads"]["chat/llama.cpp"]["timings_ms"]
        self.assertEqual(forecast["first_signed_error_ms"]["p95"], -3)
        self.assertEqual(forecast["first_absolute_error_ms"]["p95"], 3)
        self.assertEqual(forecast["finish_absolute_error_ms"]["samples"], 1)
        self.assertEqual(forecast["finish_absolute_error_ms"]["mean"], 15)
        interactive = report["workloads"]["interactive"]["timings_ms"]
        self.assertEqual(interactive["decision_ms"]["p95"], 0.25)
        self.assertEqual(interactive["queue_wait_ms"]["p95"], 60)


if __name__ == "__main__":
    unittest.main()

"""Exercise the release verifier without Docker or public network access."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

SCRIPT = Path(__file__).resolve().parents[1] / "scripts/verify-webgateway-runtime.sh"
STATUS = {
    "ready": True, "webgateway_ready": True, "cef_build_enabled": True,
    "cef_runtime_enabled": False, "rendered_browser_ready": False,
    "browser_session_enabled": False, "session_backend": "broker_fallback",
    "outbound_boundary_required": True, "data_release_required": True,
}
DOCKER = r"""
import json, os, pathlib, sys
args = sys.argv[1:]
log = pathlib.Path(os.environ["VERIFIER_CALLS"])
with log.open("a") as stream:
    stream.write(json.dumps(args) + "\n")
if args[0] == "run":
    assert ["--network", "none"] == args[args.index("--network"):args.index("--network") + 2]
    assert args[args.index("--memory") + 1] == "2g"
    assert args[args.index("--cpus") + 1] == "2"
    if "--cef-smoke-test" in args:
        raise SystemExit(17 if os.environ.get("VERIFIER_SMOKE_FAIL") == "1" else 0)
    counter = log.with_suffix(".count")
    number = int(counter.read_text()) + 1 if counter.exists() else 1
    counter.write_text(str(number))
    print("fixture-" + str(number))
elif args[0] == "inspect":
    print("false" if os.environ.get("VERIFIER_DEAD") == "1" else "true")
elif args[0] == "exec":
    assert args[2:5] == ["/usr/bin/curl", "--disable", "--noproxy"]
    assert args[5] == "*"
    if args[-1].endswith("/status"):
        print(os.environ["VERIFIER_STATUS"])
    elif args[-1].endswith("/fetch"):
        payload = json.loads(args[args.index("-d") + 1])
        assert payload == {"url": "https://example.com"}
        print(os.environ["VERIFIER_DENIAL"])
        print(os.environ["VERIFIER_CODE"])
    else:
        raise AssertionError(args)
elif args[0] == "logs":
    print("fixture daemon log")
elif args[0] != "rm":
    raise AssertionError(args)
"""


class WebgatewayRuntimeVerifierTests(unittest.TestCase):
    def run_verifier(self, status=None, code="403", error="egress_release_required",
                     dead=False, smoke_fail=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            docker = root / "docker"
            docker.write_text("#!" + sys.executable + "\n" + DOCKER)
            docker.chmod(0o755)
            sleep = root / "sleep"
            sleep.write_text("#!/bin/sh\nexit 0\n")
            sleep.chmod(0o755)
            calls = root / "calls.jsonl"
            env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ["PATH"],
                       VERIFIER_CALLS=str(calls),
                       VERIFIER_STATUS=status if isinstance(status, str) else json.dumps(STATUS if status is None else status),
                       VERIFIER_DENIAL=json.dumps({"error": {"code": error}}),
                       VERIFIER_CODE=code, VERIFIER_DEAD="1" if dead else "0",
                       VERIFIER_SMOKE_FAIL="1" if smoke_fail else "0")
            result = subprocess.run(["bash", str(SCRIPT), "fixture-image", str(docker)],
                                    env=env, capture_output=True, text=True, timeout=30)
            records = [json.loads(line) for line in calls.read_text().splitlines()]
            return result, records

    def test_managed_boundary_passes_three_normal_starts(self):
        result, calls = self.run_verifier()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(sum(row[0] == "run" and "-d" in row for row in calls), 3)
        self.assertEqual(sum(row[0] == "exec" and row[-1].endswith("/fetch") for row in calls), 3)
        self.assertEqual([row[-1] for row in calls if row[0] == "rm"],
                         ["fixture-1", "fixture-2", "fixture-3"])

    def test_wrong_missing_or_nested_readiness_is_refused(self):
        cases = [{}, "not-json",
                 {**STATUS, "ready": 1},
                 {**STATUS, "ready": "true"},
                 {key: value for key, value in STATUS.items() if key != "data_release_required"},
                 {**STATUS, "outbound_boundary_required": False},
                 {**STATUS, "cef_runtime_enabled": True},
                 {**STATUS, "ready": False,
                  "nested": {"rendered_browser_ready": True, "ready": True}}]
        for status in cases:
            with self.subTest(status=status):
                result, calls = self.run_verifier(status=status)
                self.assertNotEqual(result.returncode, 0)
                self.assertFalse(any(row[0] == "exec" and row[-1].endswith("/fetch") for row in calls))
                self.assertIn(["rm", "-f", "fixture-1"], calls)

    def test_public_operation_needs_exact_release_denial(self):
        for code, error in [("200", "egress_release_required"), ("403", "unauthorized")]:
            with self.subTest(code=code, error=error):
                result, calls = self.run_verifier(code=code, error=error)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(["rm", "-f", "fixture-1"], calls)

    def test_early_container_exit_is_refused(self):
        result, calls = self.run_verifier(dead=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(any(row[0] == "exec" for row in calls))
        self.assertIn(["rm", "-f", "fixture-1"], calls)

    def test_cef_smoke_failure_is_not_ignored(self):
        result, calls = self.run_verifier(smoke_fail=True)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse(any(row[0] == "run" and "-d" in row for row in calls))


if __name__ == "__main__":
    unittest.main()

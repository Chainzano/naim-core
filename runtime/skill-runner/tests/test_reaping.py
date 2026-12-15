"""Tests that no ended sandbox process stays a zombie.

A stop of a call can end the outer bubblewrap before the sandbox PID 1. The
kernel then gives the sandbox PID 1 to the nearest child reaper. In a plane
that was the service itself (PID 1 of the container), and it waited only for
its own children: on buildhost the service of one plane had 137 zombie `bwrap`
processes after 40 minutes. The entrypoint now starts tini as the reaper.

`reap_worker.py` runs the calls in a child process. The image has tini; set
NAIM_SKILL_LAUNCHER=bubblewrap to make these tests fail, not skip, when
bubblewrap or tini is not available.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import unittest

from naim_skill_runner.sandbox import RUNNER_ROOT

from .fixtures import launcher_name

REQUIRED = launcher_name() == "bubblewrap"
# The CI image sets the launcher; a developer machine may not have tini.
TINI_REQUIRED = os.environ.get("NAIM_SKILL_LAUNCHER") == "bubblewrap"
AVAILABLE = shutil.which("bwrap") is not None and sys.platform == "linux"
ENTRYPOINT = RUNNER_ROOT / "entrypoint.sh"
OUTCOMES = ["completed=completed:ok", "task_error=completed:error",
            "program_exit=failed:program_exit", "timeout=failed:timeout",
            "suspended=suspended"]


def run_worker(prefix: list[str], reaper: str) -> dict:
    result = subprocess.run(
        [*prefix, sys.executable, "-m", "tests.reap_worker",
         "--reaper", reaper],
        cwd=RUNNER_ROOT, capture_output=True, text=True, timeout=180,
        check=False)
    if result.returncode != 0:
        raise AssertionError(f"exit {result.returncode}: {result.stderr}")
    return json.loads(result.stdout.strip().splitlines()[-1])


@unittest.skipUnless(REQUIRED or AVAILABLE, "bubblewrap is not available")
class ReapingTests(unittest.TestCase):
    def test_a_reaper_that_does_not_wait_keeps_zombies(self):
        # Negative control: the worker is the child reaper and waits only
        # for its own children, as the service did as PID 1. The check of
        # the next test must see these zombies.
        report = run_worker([], "self")
        self.assertEqual(report["outcomes"], OUTCOMES, report)
        self.assertGreater(report["reaperZombies"], 0, report)

    @unittest.skipUnless(TINI_REQUIRED or shutil.which("tini"),
                         "tini is not available")
    def test_entrypoint_reaps_every_ended_sandbox(self):
        report = run_worker([str(ENTRYPOINT)], "parent")
        self.assertEqual(report["outcomes"], OUTCOMES, report)
        self.assertEqual(report["reaper"], "tini", report)
        self.assertEqual(report["reaperZombies"], 0, report)
        self.assertEqual(report["ownZombies"], 0, report)


if __name__ == "__main__":
    unittest.main()

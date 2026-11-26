"""Contract suite of the executor: the same cases on every launcher.

NAIM_SKILL_LAUNCHER chooses the launcher: `bubblewrap`, `seatbelt`,
`appcontainer` (NAIM_SKILL_SANDBOX_HELPER is `naim-skill-sandbox.exe`) or
`none`. Without it the suite uses the sandbox of this platform when it is
available. The cases are the probes of the self-test
(`naim_skill_runner.self_test.PROBES`) and the JSON files in `cases/`. A
client runs the same suite on its packaged runtime.
"""

from __future__ import annotations

import contextlib
import io
import json
import os
import shutil
import tempfile
import unittest
from pathlib import Path

from naim_skill_runner.__main__ import main
from naim_skill_runner.launchers import make_launcher
from naim_skill_runner.self_test import PROBES, applies, load_cases, run_case

from ..fixtures import launcher, launcher_name, seccomp_filter

CASES = [*PROBES, *load_cases(Path(__file__).parent / "cases")]


class ContractTests(unittest.TestCase):
    launcher = None

    @classmethod
    def setUpClass(cls) -> None:
        cls.launcher = launcher()

    def test_info_self_test(self):
        if launcher_name() == "none":
            self.skipTest("the self-test needs a sandbox")
        arguments = ["info", "--launcher", launcher_name()]
        helper = os.environ.get("NAIM_SKILL_SANDBOX_HELPER")
        if helper:
            arguments += ["--sandbox-helper", helper]
        if launcher_name() == "bubblewrap":
            program = seccomp_filter()
            if program is None:
                self.skipTest("bubblewrap needs a seccomp filter file")
            path = Path(tempfile.mkdtemp()) / "filter.bpf"
            path.write_bytes(program)
            self.addCleanup(shutil.rmtree, path.parent, True)
            arguments += ["--seccomp", str(path)]
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = main(arguments)
        info = json.loads(output.getvalue())
        self.assertEqual(code, 0, info)
        self.assertEqual((info["runtime"], info["libs"], info["launcher"]),
                         ("python-3.13", "naim-skill-libs-2026.11",
                          launcher_name()))
        self.assertEqual(set(info["selfTest"]["probes"]),
                         {case["name"] for case in PROBES})
        self.assertEqual(info["seccomp"], launcher_name() == "bubblewrap")

    def test_bubblewrap_needs_a_seccomp_filter(self):
        with self.assertRaisesRegex(ValueError, "--seccomp"):
            make_launcher("bubblewrap")


def _case_test(case: dict):
    def test(self: ContractTests) -> None:
        if not applies(case, self.launcher):
            self.skipTest(f"{case['name']} does not apply to "
                          f"{self.launcher.name}")
        passed, actual = run_case(case, self.launcher)
        self.assertTrue(passed, json.dumps(actual, ensure_ascii=False)[:3000])
    return test


for _case in CASES:
    setattr(ContractTests, f"test_case_{_case['name']}", _case_test(_case))


if __name__ == "__main__":
    unittest.main()

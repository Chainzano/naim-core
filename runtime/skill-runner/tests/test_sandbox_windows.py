"""Tests of the AppContainer launcher (Windows).

`ArgumentTests` run on every platform with a stand-in helper that starts the
command after `--` without isolation and writes the status file. The real
helper `naim-skill-sandbox.exe` runs only on Windows: set
NAIM_SKILL_SANDBOX_HELPER, and NAIM_SKILL_LAUNCHER=appcontainer for the
contract suite.
"""

from __future__ import annotations

import json
import os
import stat
import sys
import unittest
from unittest import mock
from pathlib import Path

from naim_skill_runner import SkillRunner, sandbox_windows
from naim_skill_runner.sandbox_windows import AppContainerLauncher, base_python
from naim_skill_runner.self_test import self_test

from .fixtures import ANY_INPUT, ANY_OUTPUT, PackageTestCase, single_skill

STAND_IN = """#!{python}
import json, subprocess, sys
arguments = sys.argv[1:]
options, command = arguments[:arguments.index("--")], arguments[arguments.index("--") + 1:]
values = {{}}
for name, value in zip(options[::2], options[1::2]):
    values.setdefault(name, []).append(value)
with open({record!r}, "w") as stream:
    json.dump({{"options": values, "command": command}}, stream)
code = subprocess.run(command).returncode
with open(values["--status"][0], "w") as stream:
    json.dump({{"exit": code, "limit": {limit!r}}}, stream)
sys.exit(code)
"""


def _through_python(popen):
    """Start the stand-in helper with Python: a sandbox of the test host can
    refuse to execute files of a temporary folder."""
    def start(arguments, *args, **kwargs):
        return popen([sys.executable, *arguments], *args, **kwargs)
    return start


@unittest.skipIf(sys.platform == "win32", "the stand-in helper is a script")
class ArgumentTests(PackageTestCase):
    def setUp(self) -> None:
        super().setUp()
        patcher = mock.patch.object(sandbox_windows, "_popen",
                                    _through_python(sandbox_windows._popen))
        patcher.start()
        self.addCleanup(patcher.stop)

    def helper(self, limit: str = "") -> Path:
        path = self.root / f"helper-{limit or 'none'}"
        path.write_text(STAND_IN.format(python=sys.executable, limit=limit,
                                        record=str(self.root / "record.json")),
                        encoding="utf-8")
        path.chmod(path.stat().st_mode | stat.S_IXUSR)
        return path

    def test_command_line_and_copied_packages(self):
        package = self.package("probe", {"skill.py": single_skill(
            "probe", 'return {"cwd": os.getcwd(), "temp": os.environ["HOME"]}')
            .replace("from naim_skill", "import os\nfrom naim_skill")})
        seen = {}
        launcher = AppContainerLauncher(self.helper())
        original = launcher.start

        def start(packages, memory_mb, timeout_ms):
            launched = original(packages, memory_mb, timeout_ms)
            seen["root"] = Path(launched.package_root)
            return launched

        launcher.start = start
        outcome = SkillRunner(launcher).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT)
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        data = outcome.result["data"]
        self.assertEqual(Path(data["cwd"]), Path(data["temp"]))
        self.assertEqual(Path(data["cwd"]).name, "tmp")
        self.assertFalse(seen["root"].exists(), "the call folder is removed")
        record = json.loads((self.root / "record.json").read_text())
        options = record["options"]
        self.assertEqual((options["--profile"], options["--memory-mb"],
                          options["--cpu-ms"]),
                         (["Maglev.SkillExec"], ["576"], ["30000"]))
        self.assertEqual(options["--ro"], [
            str(seen["root"]), str(launcher.python.parent),
            str(launcher.libraries)])
        self.assertEqual(Path(options["--temp"][0]).parent, seen["root"].parent)
        self.assertEqual(record["command"][:4],
                         [str(launcher.python), "-S", "-s", "-P"])

    def test_status_limit_is_the_task_error(self):
        package = self.package("probe", {"skill.py": single_skill(
            "probe", "raise SystemExit(3)")})
        outcome = SkillRunner(AppContainerLauncher(self.helper(
            "memory_limit"))).run([package], {}, input_schema=ANY_INPUT,
                                  output_schema=ANY_OUTPUT)
        self.assertEqual((outcome.status, outcome.error),
                         ("failed", "memory_limit"))


class BasePythonTests(PackageTestCase):
    def test_virtual_environment_interpreter(self):
        home = self.root / "Python313"
        scripts = self.root / "venv" / "Scripts"
        scripts.mkdir(parents=True)
        (self.root / "venv" / "pyvenv.cfg").write_text(
            f"home = {home}\ninclude-system-site-packages = false\n",
            encoding="utf-8")
        self.assertEqual(base_python(scripts / "python.exe"),
                         home / "python.exe")
        self.assertEqual(base_python(home / "python.exe"), home / "python.exe")


HELPER = os.environ.get("NAIM_SKILL_SANDBOX_HELPER", "")


@unittest.skipUnless(sys.platform == "win32" and HELPER,
                     "needs Windows and NAIM_SKILL_SANDBOX_HELPER")
class AppContainerTests(unittest.TestCase):
    def test_self_test(self):
        report = self_test(AppContainerLauncher(HELPER))
        self.assertTrue(report["passed"], report)


if __name__ == "__main__":
    unittest.main()

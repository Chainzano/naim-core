"""Tests of the Seatbelt launcher (macOS).

The contract suite (`tests/contract/`) runs the sandbox probes on this
launcher. These tests check the profile and the device example with the
pinned libraries.
"""

from __future__ import annotations

import base64
import os
import sys
import unittest
from pathlib import Path

from naim_skill_runner import BackendReply, SkillRunner

from .fixtures import (ANY_INPUT, ANY_OUTPUT, PDF_INPUT, PDF_OUTPUT,
                       PackageTestCase, minimal_pdf, single_skill)

AVAILABLE = sys.platform == "darwin" and Path("/usr/bin/sandbox-exec").is_file()


@unittest.skipUnless(AVAILABLE, "Seatbelt is only on macOS")
class SeatbeltTests(PackageTestCase):
    def setUp(self) -> None:
        super().setUp()
        from naim_skill_runner.sandbox_macos import SeatbeltLauncher
        self.launcher = SeatbeltLauncher()

    def test_profile_denies_by_default(self):
        profile = self.launcher.profile(Path("/p"), Path("/t"), [Path("/d")])
        self.assertTrue(profile.startswith("(version 1)\n(deny default)\n"))
        for rule in ("network", "process-fork", "mach-lookup"):
            self.assertNotIn(rule, profile)
        self.assertIn(f'(allow process-exec (literal "{self.launcher.python}"))',
                      profile)
        self.assertIn('(allow file-read* file-write* (subpath "/t"))', profile)
        self.assertIn('(subpath "/d")', profile)

    def test_home_metadata_is_denied(self):
        # The prefix comes from sys.base_prefix, not from the parent of bin/.
        self.assertEqual(self.launcher.prefix, Path(sys.base_prefix).resolve())
        home = Path.home()
        hidden = home / f".naim-skill-probe-{os.getpid()}"
        hidden.mkdir()
        self.addCleanup(hidden.rmdir)
        source = single_skill("probe", f"""
            found = {{}}
            for path in ({str(hidden)!r}, {str(self.launcher.prefix)!r}):
                try:
                    os.stat(path)
                    found[path] = True
                except OSError:
                    found[path] = False
            return found
        """).replace("from naim_skill", "import os\nfrom naim_skill")
        package = self.package("probe", {"skill.py": source})
        outcome = SkillRunner(self.launcher).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT)
        self.assertEqual(outcome.result["data"],
                         {str(hidden): False, str(self.launcher.prefix): True},
                         outcome.to_json())

    def test_footprint_of_this_process(self):
        from naim_skill_runner.sandbox_macos import phys_footprint
        self.assertGreater(phys_footprint(os.getpid()) or 0, 1024 * 1024)

    def test_pdf_word_count_on_the_device(self):
        pdf = minimal_pdf(["NAIM runs skills", "naim and NAIM"])

        def files(op, args, timeout):
            return BackendReply(base64.b64encode(pdf).decode(),
                                receipt={"op": op, "path": args["path"]})

        outcome = SkillRunner(self.launcher, {"files": files}).run(
            self.pdf_chain(), {"grantId": "g", "path": "doc.pdf",
                               "word": "naim"},
            input_schema=PDF_INPUT, output_schema=PDF_OUTPUT)
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        self.assertEqual(outcome.result["data"]["count"], 3)


if __name__ == "__main__":
    unittest.main()

"""The controller copies of the runner tables must equal the runner tables.

The controller (C++) checks client journals with the operation table and
uses the version limit defaults. The test reads them from the controller
header in a naim-node checkout; a runner copy without the controller skips.
"""

from __future__ import annotations

import re
import unittest
from pathlib import Path

from naim_skill._operations import OPERATIONS
from naim_skill_runner import Limits

HEADER = (Path(__file__).resolve().parents[3] / "control" / "include" / "naim"
          / "control" / "skills" / "skill_version_input.h")


@unittest.skipUnless(HEADER.is_file(), "no controller source in this checkout")
class ControllerTableTests(unittest.TestCase):
    def setUp(self) -> None:
        self.text = HEADER.read_text(encoding="utf-8")

    def test_operations(self):
        table = re.search(r"kSkillOperations\[\] = \{(.*?)\n\};", self.text, re.S)
        self.assertIsNotNone(table)
        rows = re.findall(r'\{"([^"]+)", "([^"]+)", "([^"]+)"\}', table.group(1))
        self.assertEqual({name: (effect, group) for name, effect, group in rows},
                         {name: (item.effect, item.group)
                          for name, item in OPERATIONS.items()})

    def test_limit_defaults(self):
        values = {name: int(value) for name, value in re.findall(
            r"inline constexpr int (kSkill\w+) = (\d+);", self.text)}
        limits = Limits()
        self.assertEqual(
            (values["kSkillTimeoutMs"], values["kSkillMemoryMb"],
             values["kSkillOutputKb"], values["kSkillCtxCalls"]),
            (limits.timeout_ms, limits.memory_mb, limits.output_kb,
             limits.ctx_calls))


if __name__ == "__main__":
    unittest.main()

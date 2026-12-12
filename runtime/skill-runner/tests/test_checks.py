"""Tests of the static checks of skill packages."""

from __future__ import annotations

import os
import unittest

from naim_skill_runner import check_package
from naim_skill_runner.checks import PACKAGE_LIMIT

from .fixtures import CSV_REPORT, CSV_REPORT_TEST, TABLE_READ, PackageTestCase


class CheckTests(PackageTestCase):
    def checks(self, source: str, *, tests: dict[str, str] | None = None,
               skill_id: str = "probe", entrypoint: str = "skill:Probe",
               ancestors: tuple[str, ...] = (),
               ctx_groups: frozenset[str] = frozenset({"files"})) -> set[str]:
        files = {"skill.py": source, **(tests or {})}
        package = self.package(skill_id, files)
        problems = check_package(package.directory, skill_id, entrypoint,
                                 ancestors, ctx_groups)
        return {problem.check for problem in problems}

    def probe(self, body: str, imports: str = "") -> set[str]:
        return self.checks(imports + "\nfrom naim_skill import Skill\n\n\n"
                           "class Probe(Skill):\n"
                           "    skill_id = 'probe'\n\n"
                           "    def execute(self, args, ctx):\n"
                           f"        {body}\n"
                           "        return {}\n")

    def test_design_example_passes(self):
        self.assertEqual(self.checks(TABLE_READ, skill_id="table-read",
                                     entrypoint="skill:TableSkill"), set())
        self.assertEqual(self.checks(
            CSV_REPORT, tests={"tests/test_skill.py": CSV_REPORT_TEST},
            skill_id="csv-report", entrypoint="skill:CsvReportSkill",
            ancestors=("table-read",)), set())

    def test_forbidden_modules(self):
        for module in ("os", "sys", "subprocess", "socket", "ctypes", "random",
                       "time", "pathlib", "importlib", "multiprocessing",
                       "uuid", "secrets", "operator", "threading"):
            with self.subTest(module=module):
                self.assertIn("imports", self.probe("pass", f"import {module}"))
        self.assertIn("imports", self.probe("pass", "from os import path"))

    def test_allowed_libraries(self):
        self.assertEqual(self.probe(
            "pass", "import pandas as pd\nimport numpy\nfrom pypdf import "
            "PdfReader\nfrom dateutil import parser\nimport docx\n"), set())

    def test_forbidden_calls(self):
        for body in ("eval('1')", "exec('x = 1')", "open('/etc/passwd')",
                     "getattr(ctx, 'files')", "__import__('os')",
                     "compile('1', 'x', 'eval')", "globals()", "breakpoint()"):
            with self.subTest(body=body):
                self.assertIn("calls", self.probe(body))

    def test_dunder_attributes(self):
        self.assertIn("attributes", self.probe("().__class__.__base__"))
        self.assertIn("attributes", self.probe("print(__builtins__)"))
        self.assertEqual(self.probe("super().__init__()"), set())

    def test_nondeterministic_values(self):
        cases = [
            ("import datetime", "datetime.datetime.now()"),
            ("from datetime import datetime", "datetime.now()"),
            ("from datetime import date", "date.today()"),
            ("import datetime", "clock = datetime.datetime; clock.now()"),
            ("", "ctx.now().now()"),
            ("import numpy as np", "np.random.rand()"),
            ("from numpy import random", "random.rand()"),
            ("import pandas as pd", "pd.Timestamp.now()"),
            ("import pandas as pd", "pd.Timestamp('now')"),
            ("import pandas as pd", "pd.to_datetime(' Today ')"),
            ("import numpy as np", "np.datetime64('today')"),
        ]
        for imports, body in cases:
            with self.subTest(body=body):
                self.assertIn("determinism", self.probe(body, imports))
        self.assertEqual(self.probe("ctx.now(); ctx.random()"), set())
        self.assertEqual(self.probe("text = 'now'; text.count('now')"), set())

    def test_private_attributes_of_other_objects(self):
        self.assertIn("attributes", self.probe("ctx._channel.send({})"))
        self.assertIn("attributes", self.probe("ctx.files._channel"))
        self.assertIn("imports", self.probe("pass",
                                            "from naim_skill import _context"))
        self.assertEqual(self.checks(TABLE_READ, skill_id="table-read",
                                     entrypoint="skill:TableSkill"), set())

    def test_string_attribute_access(self):
        self.assertIn("imports", self.probe(
            "attrgetter('send.__globals__')(ctx)",
            "from operator import attrgetter"))
        self.assertIn("calls", self.probe("print(id(ctx))"))

    def test_imported_objects_are_read_only(self):
        self.assertIn("attributes", self.probe(
            "pass", "import naim_skill\nnaim_skill.Skill.run = None"))
        self.assertIn("attributes", self.probe("Skill.run = None"))
        self.assertIn("attributes", self.probe("pd.options.mode = None",
                                               "import pandas as pd"))
        self.assertIn("attributes", self.checks(
            "x = 1\n", tests={"tests/test_skill.py":
                              "import unittest\nunittest.TextTestResult."
                              "addFailure = lambda *a: None\n"}))
        self.assertEqual(self.probe("self.cache = {}; self.cache['a'] = 1"),
                         set())

    def test_private_and_test_modules(self):
        self.assertIn("imports", self.probe("pass",
                                            "from naim_skill import _child"))
        self.assertIn("imports", self.probe("pass", "import naim_skill._context"))
        self.assertIn("imports", self.probe("pass", "import naim_skill.testing"))
        self.assertIn("imports", self.probe("pass", "import unittest"))

    def test_import_problem_names_the_skill_module(self):
        package = self.package("news-fresh-2", {
            "skill.py": "from naim_skill import Skill\n\n\n"
                        "class Probe(Skill):\n    skill_id = 'news-fresh-2'\n",
            "tests/test_skill.py": "from skills.news_fresh.skill import Probe\n"})
        messages = [problem.message for problem in check_package(
            package.directory, "news-fresh-2", "skill:Probe", (),
            frozenset({"files"})) if problem.check == "imports"]
        self.assertEqual(messages, [
            "skills.news_fresh.skill is not this skill or its parent; "
            "import from skills.news_fresh_2"])

    def test_skill_imports_only_its_chain(self):
        self.assertIn("imports", self.probe(
            "pass", "from skills.other_skill.skill import Other"))
        self.assertIn("imports", self.probe("pass",
                                            "from skills import other_skill"))
        self.assertEqual(self.checks(
            "from skills.parent_skill.skill import Parent\n\n\n"
            "class Probe(Parent):\n    skill_id = 'probe'\n",
            ancestors=("parent-skill",)), set())

    def test_relative_import_stays_in_the_package(self):
        self.assertEqual(self.probe("pass", "from . import helpers"), set())
        self.assertIn("imports", self.probe("pass", "from .. import other"))

    def test_hierarchy_rules(self):
        self.assertIn("hierarchy", self.checks(
            "from naim_skill import Skill\n\n\nclass Probe(Skill):\n"
            "    def run(self, args, ctx):\n        return None\n"))
        self.assertIn("hierarchy", self.checks(
            "from naim_skill import Skill\n\n\nclass A(Skill):\n    pass\n\n\n"
            "class Probe(A, Skill):\n    pass\n"))
        self.assertIn("hierarchy", self.checks(
            "from naim_skill import Skill\n\n\nclass Other(Skill):\n    pass\n"))
        self.assertIn("hierarchy", self.checks(
            "x = 1\n", ancestors=("a", "b", "c", "d")))
        self.assertIn("hierarchy", self.checks("x = 1\n",
                                               ancestors=("probe",)))

    def test_package_rules(self):
        self.assertIn("package", self.checks("x = 1\n", skill_id="Bad_Id"))
        self.assertIn("package", self.checks("x = 1\n", entrypoint="skill"))
        self.assertIn("package", self.checks("x = 1\n",
                                             entrypoint="missing:Probe"))
        self.assertIn("syntax", self.checks("def broken(:\n"))
        self.assertIn("calls", self.checks("global state\n"))

    def test_package_size_and_links(self):
        package = self.package("probe", {"skill.py": "x = 1\n",
                                         "data.bin": b"0" * (PACKAGE_LIMIT + 1)})
        os.symlink("/etc/passwd", package.directory / "link")
        checks = [problem.message for problem in
                  check_package(package.directory, "probe", "skill:Probe")]
        self.assertTrue(any("limit" in message for message in checks))
        self.assertTrue(any("plain files" in message for message in checks))

    def test_ctx_groups(self):
        source = ("from naim_skill import Skill\n\n\nclass Probe(Skill):\n"
                  "    skill_id = 'probe'\n\n"
                  "    def execute(self, args, ctx):\n"
                  "        ctx.knowledge.search('x')\n"
                  "        return {'now': ctx.now().isoformat()}\n")
        self.assertEqual(self.checks(source, ctx_groups=frozenset()),
                         {"ctx_groups"})
        self.assertEqual(self.checks(source,
                                     ctx_groups=frozenset({"knowledge"})),
                         set())
        self.assertEqual(self.checks(source, ctx_groups=frozenset(
            {"knowledge", "disk"})), {"ctx_groups"})
        # Tests reach the test context, not the executor.
        self.assertEqual(self.checks(source.replace(
            "ctx.knowledge.search('x')\n", ""), ctx_groups=frozenset(),
            tests={"tests/test_skill.py": "def f(ctx):\n    ctx.files\n"}),
            set())

    def test_tests_may_use_the_test_context(self):
        self.assertEqual(self.checks(
            "from naim_skill import Skill\n\n\nclass Probe(Skill):\n"
            "    skill_id = 'probe'\n\n    def execute(self, args, ctx):\n"
            "        return {}\n",
            tests={"tests/test_skill.py":
                   "import unittest\nfrom naim_skill.testing import "
                   "FakeContext\nfrom ..skill import Probe\n"}), set())


if __name__ == "__main__":
    unittest.main()

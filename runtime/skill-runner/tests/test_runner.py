"""Tests of the skill executor: protocol, journal, contract and limits.

The tests use the sandbox of the platform when it is available
(NAIM_SKILL_LAUNCHER, see fixtures.launcher_name).
"""

from __future__ import annotations

import base64
import time
import unittest
from datetime import datetime, timezone
from unittest.mock import Mock, patch

from naim_skill_runner import (BackendError, BackendReply, JournalEntry,
                               Limits, SkillRunner)

from .fixtures import (ANY_INPUT, ANY_OUTPUT, CSV_INPUT, CSV_OUTPUT,
                       PDF_INPUT, PDF_OUTPUT, PackageTestCase, launcher,
                       minimal_pdf, single_skill)

SALES = "date,amount\n2026-01-01,2.5\n2026-01-02,4\n2026-01-03,10\n"


class FileBackend:
    """Client Hands for tests: answers file operations from memory."""

    def __init__(self, files: dict[str, bytes]) -> None:
        self.files = files
        self.calls: list[str] = []

    def __call__(self, op: str, args: dict, timeout: float) -> BackendReply:
        self.calls.append(op)
        path = args["path"]
        if op == "files.read_bytes":
            if path not in self.files:
                raise BackendError(f"File not found: {path}",
                                   receipt={"op": op, "path": path,
                                            "found": False})
            return BackendReply(
                base64.b64encode(self.files[path]).decode("ascii"),
                receipt={"op": op, "path": path,
                         "size": len(self.files[path])})
        if op == "files.write_bytes":
            self.files[path] = base64.b64decode(args["data"])
            return BackendReply({"path": path}, receipt={"op": op,
                                                         "path": path})
        raise BackendError(f"Unsupported operation {op}")


class RunnerTests(PackageTestCase):
    def runner(self, **backends) -> SkillRunner:
        return SkillRunner(launcher(), backends)

    def simple(self, body: str, effects: tuple[str, ...] = ("none",),
               **options):
        package = self.package("probe", {
            "skill.py": single_skill("probe", body, effects)}, effects=effects)
        return self.runner(**options.pop("backends", {})).run(
            [package], options.pop("arguments", {}),
            input_schema=options.pop("input_schema", ANY_INPUT),
            output_schema=options.pop("output_schema", ANY_OUTPUT),
            **options)

    def test_schema_references_stay_local(self):
        local = {"$defs": {"value": {"type": "object"}}, "$ref": "#/$defs/value"}
        self.assertEqual(self.simple("return {}", input_schema=local,
                                    output_schema=local).status, "completed")
        missing = {"$ref": "urn:naim:test:unregistered"}
        self.assertEqual(self.simple("return {}", input_schema=missing).error,
                         "invalid_arguments: unresolved schema reference")
        self.assertEqual(self.simple("return {}", output_schema=missing).violation,
                         "output_schema: unresolved schema reference")

    def test_input_schema_timeout_does_not_start_the_program(self):
        launcher_fixture = Mock()
        runner = SkillRunner(launcher_fixture)
        journal = [JournalEntry(0, "clock.now", {}, True,
                                "2026-01-01T00:00:00+00:00")]
        with patch("naim_skill_runner.runner.validate",
                   side_effect=TimeoutError) as validate:
            outcome = runner.run(
                self.csv_chain(), {"grantId": "g", "path": "sales.csv"},
                input_schema=CSV_INPUT, output_schema=CSV_OUTPUT,
                journal=journal)

        validate.assert_called_once()
        launcher_fixture.start.assert_not_called()
        self.assertEqual((outcome.status, outcome.error, outcome.violation),
                         ("failed", "timeout", ""))
        self.assertEqual(outcome.journal, tuple(journal))
        self.assertIsNone(outcome.result)

    def test_output_schema_timeout_keeps_the_call_journal(self):
        files = FileBackend({"sales.csv": SALES.encode()})
        deadlines = []

        def validate_fixture(schema, instance, deadline, *, output_schema=None):
            deadlines.append(deadline)
            if schema == CSV_OUTPUT:
                self.assertEqual(instance["total"], 16.5)
                raise TimeoutError
            self.assertEqual(schema, CSV_INPUT)
            self.assertEqual(output_schema, CSV_OUTPUT)
            return ""

        with patch("naim_skill_runner.runner.validate", side_effect=validate_fixture):
            outcome = self.runner(files=files).run(
                self.csv_chain(), {"grantId": "g", "path": "sales.csv"},
                input_schema=CSV_INPUT, output_schema=CSV_OUTPUT)

        self.assertEqual((outcome.status, outcome.error, outcome.violation),
                         ("failed", "timeout", ""))
        self.assertIsNone(outcome.result)
        self.assertEqual(len(deadlines), 2)
        self.assertEqual(deadlines[0], deadlines[1])
        self.assertEqual(files.calls, ["files.read_bytes"])
        self.assertEqual([entry.receipt for entry in outcome.journal],
                         [{"op": "files.read_bytes", "path": "sales.csv",
                           "size": len(SALES)}])

    def test_design_example_completes(self):
        files = FileBackend({"sales.csv": SALES.encode()})
        outcome = self.runner(files=files).run(
            self.csv_chain(), {"grantId": "g", "path": "sales.csv"},
            input_schema=CSV_INPUT, output_schema=CSV_OUTPUT)
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        self.assertEqual(outcome.result["data"]["total"], 16.5)
        self.assertEqual(outcome.result["message"],
                         "Итог 16.50, источник sales.csv")
        self.assertEqual(outcome.result["evidence"],
                         [{"op": "files.read_bytes", "path": "sales.csv",
                           "size": len(SALES)}])
        self.assertEqual(files.calls, ["files.read_bytes"])

    def test_client_operation_suspends_and_resumes(self):
        chain = self.csv_chain()
        runner = self.runner()
        arguments = {"grantId": "g", "path": "sales.csv"}
        first = runner.run(chain, arguments, input_schema=CSV_INPUT,
                           output_schema=CSV_OUTPUT)
        self.assertEqual(first.status, "suspended", first.to_json())
        self.assertEqual(first.pending.op, "files.read_bytes")
        self.assertEqual(first.pending.effect, "read")
        self.assertEqual(first.pending.group, "files")
        answer = first.pending.complete(
            base64.b64encode(SALES.encode()).decode("ascii"),
            receipt={"client": "maglev", "path": "sales.csv"})
        second = runner.run(chain, arguments, input_schema=CSV_INPUT,
                            output_schema=CSV_OUTPUT,
                            journal=[*first.journal, answer])
        self.assertEqual(second.status, "completed", second.to_json())
        self.assertEqual(second.result["data"]["total"], 16.5)
        self.assertEqual(second.result["evidence"],
                         [{"client": "maglev", "path": "sales.csv"}])

    def test_replay_does_not_repeat_effects(self):
        puts = []

        def http(op, args, timeout):
            puts.append(args["url"])
            return BackendReply({"status": 200}, receipt={"get": args["url"]})

        package = self.package("probe", {"skill.py": single_skill("probe", """
            ctx.http.get("https://example.test/note")
            data = ctx.files.read_text("g", "a.txt")
            return {"text": data}
        """, ("read", "network"))}, effects=("read", "network"))
        runner = self.runner(http=http)
        first = runner.run([package], {}, input_schema=ANY_INPUT,
                           output_schema=ANY_OUTPUT)
        self.assertEqual(first.status, "suspended", first.to_json())
        self.assertEqual(puts, ["https://example.test/note"])
        answer = first.pending.complete(base64.b64encode(b"hi").decode())
        second = runner.run([package], {}, input_schema=ANY_INPUT,
                            output_schema=ANY_OUTPUT,
                            journal=[*first.journal, answer])
        self.assertEqual(second.result["data"], {"text": "hi"})
        self.assertEqual(puts, ["https://example.test/note"])
        self.assertEqual(second.result["evidence"],
                         [{"get": "https://example.test/note"}])

    def test_journal_mismatch_is_a_violation(self):
        journal = [JournalEntry(0, "files.read_bytes",
                                {"grantId": "g", "path": "other.csv"}, True,
                                base64.b64encode(SALES.encode()).decode())]
        outcome = self.runner().run(
            self.csv_chain(), {"grantId": "g", "path": "sales.csv"},
            input_schema=CSV_INPUT, output_schema=CSV_OUTPUT, journal=journal)
        self.assertEqual(outcome.status, "failed")
        self.assertTrue(outcome.violation.startswith("journal_mismatch"))

    def test_shorter_path_than_the_journal_is_a_violation(self):
        journal = [JournalEntry(0, "clock.now", {}, True,
                                "2026-01-01T00:00:00+00:00")]
        outcome = self.simple("return {}", journal=journal)
        self.assertTrue(outcome.violation.startswith("journal_mismatch"))

    def test_undeclared_effect_is_a_violation(self):
        outcome = self.simple('ctx.files.write_text("g", "x", "y")\nreturn {}',
                              ("read",))
        self.assertEqual(outcome.status, "failed")
        self.assertTrue(outcome.violation.startswith("undeclared_effect"))

    def test_undeclared_group_is_a_violation(self):
        package = self.package("probe", {"skill.py": single_skill(
            "probe", 'return {"hits": ctx.knowledge.search("x")}', ("read",))},
            effects=("read",), ctx_groups=frozenset({"files"}))
        outcome = self.runner().run([package], {}, input_schema=ANY_INPUT,
                                    output_schema=ANY_OUTPUT)
        self.assertEqual((outcome.status, outcome.violation),
                         ("failed", "undeclared_group: knowledge.search"))
        # clock and random need no group.
        clock = self.package("probe", {"skill.py": single_skill(
            "probe", 'return {"now": ctx.now().isoformat()}')},
            ctx_groups=frozenset())
        self.assertEqual(self.runner().run(
            [clock], {}, input_schema=ANY_INPUT,
            output_schema=ANY_OUTPUT).status, "completed")

    def test_child_declares_the_groups_of_its_parent(self):
        table, report = self.csv_chain()
        report = report.__class__(report.skill_id, report.version,
                                  report.entrypoint, report.effects,
                                  report.directory, frozenset({"knowledge"}))
        with self.assertRaisesRegex(ValueError, "ctxGroups of its parent"):
            self.runner().run([table, report], {"grantId": "g", "path": "x"},
                              input_schema=CSV_INPUT, output_schema=CSV_OUTPUT)
        unknown = table.__class__(table.skill_id, table.version,
                                  table.entrypoint, table.effects,
                                  table.directory, frozenset({"disk"}))
        with self.assertRaisesRegex(ValueError, "Unknown ctxGroups"):
            self.runner().run([unknown], {}, input_schema=ANY_INPUT,
                              output_schema=ANY_OUTPUT)

    def test_invalid_arguments_do_not_start_the_program(self):
        outcome = self.runner().run(
            self.csv_chain(), {"grantId": 7}, input_schema=CSV_INPUT,
            output_schema=CSV_OUTPUT)
        self.assertEqual(outcome.status, "failed")
        self.assertTrue(outcome.error.startswith("invalid_arguments"))
        self.assertEqual(outcome.violation, "")

    def test_output_schema_is_a_contract(self):
        outcome = self.simple('return {"total": "many"}',
                              output_schema=CSV_OUTPUT)
        self.assertTrue(outcome.violation.startswith("output_schema"))

    def test_task_errors_are_results(self):
        outcome = self.simple('raise ValueError("Таблица пуста")')
        self.assertEqual(outcome.status, "completed")
        self.assertEqual(outcome.result["status"], "error")
        self.assertEqual(outcome.result["message"], "ValueError: Таблица пуста")
        self.assertEqual(outcome.violation, "")

    def test_backend_error_reaches_the_program(self):
        outcome = self.runner(files=FileBackend({})).run(
            self.csv_chain(), {"grantId": "g", "path": "absent.csv"},
            input_schema=CSV_INPUT, output_schema=CSV_OUTPUT)
        self.assertEqual(outcome.result["status"], "error")
        self.assertIn("File not found", outcome.result["message"])
        self.assertEqual(outcome.result["evidence"],
                         [{"op": "files.read_bytes", "path": "absent.csv",
                           "found": False}])

    def test_needs_input(self):
        outcome = self.runner().run(self.csv_chain(), {"grantId": "g", "path": ""},
                                    input_schema=CSV_INPUT,
                                    output_schema=CSV_OUTPUT)
        self.assertEqual(outcome.result["status"], "needs_input")
        self.assertEqual(outcome.journal, ())

    def test_hierarchy_must_match_the_version_records(self):
        chain = self.csv_chain()
        wrong = chain[-1].__class__(chain[-1].skill_id, 3, chain[-1].entrypoint,
                                    frozenset({"read", "write"}),
                                    chain[-1].directory, chain[-1].ctx_groups)
        outcome = self.runner().run([chain[0], wrong], {"grantId": "g",
                                                        "path": "x"},
                                    input_schema=CSV_INPUT,
                                    output_schema=CSV_OUTPUT)
        self.assertIn("effects differ", outcome.violation)
        outcome = self.runner().run([chain[-1]], {"grantId": "g", "path": "x"},
                                    input_schema=CSV_INPUT,
                                    output_schema=CSV_OUTPUT)
        self.assertIn("Cannot load", outcome.violation)

    def test_violation_names_the_chain_version(self):
        chain = self.csv_chain()
        (chain[0].directory / "skill.py").write_text(
            (chain[0].directory / "skill.py").read_text(encoding="utf-8")
            .replace('skill_id = "table-read"', 'skill_id = "other"'),
            encoding="utf-8")
        outcome = self.runner().run(chain, {"grantId": "g", "path": "x"},
                                    input_schema=CSV_INPUT,
                                    output_schema=CSV_OUTPUT)
        self.assertIn("skill_id must be table-read", outcome.violation)
        self.assertEqual(outcome.violation_source,
                         {"skillId": "table-read", "version": 2})
        report = self.runner().run_tests(chain)
        self.assertEqual(report.violation_source,
                         {"skillId": "table-read", "version": 2})

    def test_violation_of_the_called_version(self):
        package = self.package("probe", {"skill.py": single_skill(
            "probe", "return {}").replace("skill_id = 'probe'",
                                          "skill_id = 'wrong'")})
        forged = package.__class__("probe", 7, package.entrypoint,
                                   package.effects, package.directory)
        outcome = self.runner().run([forged], {}, input_schema=ANY_INPUT,
                                    output_schema=ANY_OUTPUT)
        self.assertEqual(outcome.violation_source,
                         {"skillId": "probe", "version": 7})
        self.assertIsNone(self.simple("return {}").violation_source)

    def test_run_must_not_be_overridden(self):
        package = self.package("probe", {"skill.py": """
            from naim_skill import Result, Skill


            class TestSkill(Skill):
                skill_id = "probe"

                def run(self, args, ctx):
                    return Result(status="ok")

                def execute(self, args, ctx):
                    return {}
        """})
        outcome = self.runner().run([package], {}, input_schema=ANY_INPUT,
                                    output_schema=ANY_OUTPUT)
        self.assertIn("must not override run", outcome.violation)

    def test_timeout(self):
        outcome = self.simple("while True:\n    pass",
                              limits=Limits(timeout_ms=1500))
        self.assertEqual((outcome.status, outcome.error), ("failed", "timeout"))

    def test_context_call_limit(self):
        outcome = self.simple("for _ in range(10):\n    ctx.now()\nreturn {}",
                              limits=Limits(ctx_calls=5))
        self.assertEqual(outcome.error, "ctx_call_limit")
        self.assertEqual(len(outcome.journal), 5)

    def test_output_limit(self):
        outcome = self.simple('return {"text": "x" * 300000}',
                              limits=Limits(output_kb=256))
        self.assertEqual(outcome.error, "output_limit")
        self.assertIsNone(outcome.result)

    def test_time_and_random_are_journaled(self):
        body = 'return {"now": ctx.now().isoformat(), "value": ctx.random()}'
        package = self.package("probe", {"skill.py": single_skill("probe",
                                                                  body)})
        first = SkillRunner(
            launcher(), clock=lambda: datetime(2026, 11, 26, tzinfo=timezone.utc),
            random_source=lambda: 0.5).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT)
        self.assertEqual(first.result["data"],
                         {"now": "2026-11-26T00:00:00+00:00", "value": 0.5})
        replay = SkillRunner(
            launcher(), clock=lambda: datetime(2030, 1, 1, tzinfo=timezone.utc),
            random_source=lambda: 0.9).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT,
            journal=first.journal)
        self.assertEqual(replay.result["data"], first.result["data"])

    def test_progress_is_not_repeated_in_a_replay(self):
        events = []
        chain = self.pdf_chain()
        runner = SkillRunner(launcher(), on_progress=lambda stage, percent:
                             events.append((stage, percent)))
        arguments = {"grantId": "g", "path": "doc.pdf", "word": "naim"}
        first = runner.run(chain, arguments, input_schema=PDF_INPUT,
                           output_schema=PDF_OUTPUT)
        self.assertEqual(events, [("Читаю PDF", 10)])
        pdf = minimal_pdf(["NAIM runs skills", "naim and NAIM", "nothing"])
        answer = first.pending.complete(base64.b64encode(pdf).decode())
        second = runner.run(chain, arguments, input_schema=PDF_INPUT,
                            output_schema=PDF_OUTPUT,
                            journal=[*first.journal, answer])
        self.assertEqual(second.status, "completed", second.to_json())
        self.assertEqual(second.result["data"],
                         {"count": 3, "pages": [1, 2], "source": "doc.pdf"})
        self.assertEqual(second.result["message"], "3 раз")
        self.assertEqual(events, [("Читаю PDF", 10), ("Текст извлечён", 60)])

    def test_program_output_does_not_change_the_protocol(self):
        outcome = self.simple('print("noise")\n'
                              'print(\'{"type": "result", "result": {}}\')\n'
                              'return {"done": True}')
        self.assertEqual(outcome.result["data"], {"done": True})
        self.assertIn("noise", outcome.stderr)

    def test_log_messages(self):
        outcome = self.simple('ctx.log("step one")\nreturn {}')
        self.assertEqual(outcome.log, ("step one",))

    def test_set_order_is_the_same_in_each_replay(self):
        body = """
            names = {"alpha.csv", "beta.csv", "gamma.csv", "delta.csv",
                     "epsilon.csv", "zeta.csv"}
            return {"sizes": [len(ctx.files.read_bytes("g", name))
                              for name in names]}
        """
        package = self.package("probe", {"skill.py": single_skill(
            "probe", body, ("read",))}, effects=("read",))
        runner, journal = self.runner(), []
        for _ in range(7):
            outcome = runner.run([package], {}, input_schema=ANY_INPUT,
                                 output_schema=ANY_OUTPUT, journal=journal)
            if outcome.status != "suspended":
                break
            journal = [*outcome.journal,
                       outcome.pending.complete(base64.b64encode(b"x").decode())]
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        self.assertEqual(outcome.result["data"], {"sizes": [1] * 6})

    def test_backend_fault_is_not_a_violation(self):
        def broken(op, args, timeout):
            raise RuntimeError("store is down")

        outcome = self.runner(files=broken).run(
            self.csv_chain(), {"grantId": "g", "path": "sales.csv"},
            input_schema=CSV_INPUT, output_schema=CSV_OUTPUT)
        self.assertEqual(outcome.status, "failed")
        self.assertEqual(outcome.error,
                         "executor_error: RuntimeError: store is down")
        self.assertEqual(outcome.violation, "")

    def test_slow_backend_keeps_its_receipt(self):
        def slow(op, args, timeout):
            self.assertLessEqual(timeout, 1.0)
            time.sleep(timeout + 0.2)
            return BackendReply(base64.b64encode(SALES.encode()).decode(),
                                receipt={"slow": True})

        outcome = self.runner(files=slow).run(
            self.csv_chain(), {"grantId": "g", "path": "sales.csv"},
            input_schema=CSV_INPUT, output_schema=CSV_OUTPUT,
            limits=Limits(timeout_ms=1000))
        self.assertEqual(outcome.error, "timeout")
        self.assertEqual([entry.receipt for entry in outcome.journal],
                         [{"slow": True}])

    def test_status_line_fault_does_not_stop_the_call(self):
        def broken(stage, percent):
            raise RuntimeError("client is gone")

        package = self.package("probe", {"skill.py": single_skill(
            "probe", 'ctx.progress("one", 10)\nreturn {"done": True}')})
        outcome = SkillRunner(launcher(), on_progress=broken).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT)
        self.assertEqual(outcome.result["data"], {"done": True})

    def test_result_must_be_json_data(self):
        outcome = self.simple('return {"value": float("nan")}')
        self.assertIn("not JSON data", outcome.violation)

    def test_package_tests(self):
        report = self.runner().run_tests(self.csv_chain())
        self.assertTrue(report.passed, report.to_json())
        self.assertEqual(report.total, 2)

    def test_failing_package_tests(self):
        chain = self.csv_chain()
        test = chain[-1].directory / "tests" / "test_wrong.py"
        test.write_text("import unittest\n\n\nclass Wrong(unittest.TestCase):\n"
                        "    def test_wrong(self):\n"
                        "        self.assertEqual(1, 2)\n", encoding="utf-8")
        (chain[-1].directory / "tests" / "test_broken.py").write_text(
            "import missing_module\n", encoding="utf-8")
        report = self.runner().run_tests(chain)
        self.assertFalse(report.passed)
        self.assertEqual((report.total, report.failed), (4, 2))

    def test_skipped_and_expected_failures_do_not_pass(self):
        chain = self.csv_chain()
        (chain[-1].directory / "tests" / "test_soft.py").write_text(
            "import unittest\n\n\nclass Soft(unittest.TestCase):\n"
            "    @unittest.skip('later')\n"
            "    def test_skipped(self):\n        pass\n\n"
            "    @unittest.expectedFailure\n"
            "    def test_expected(self):\n        self.assertEqual(1, 2)\n",
            encoding="utf-8")
        report = self.runner().run_tests(chain)
        self.assertFalse(report.passed)
        self.assertEqual((report.total, report.failed, report.skipped),
                         (4, 1, 1))

    def test_package_without_tests_does_not_pass(self):
        report = self.runner().run_tests([self.package("probe", {
            "skill.py": single_skill("probe", "return {}")})])
        self.assertFalse(report.passed)
        self.assertEqual(report.total, 0)


if __name__ == "__main__":
    unittest.main()

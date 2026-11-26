"""Tests of the naim_skill base package and its test context."""

from __future__ import annotations

import unittest
from datetime import datetime, timezone

from naim_skill import Context, ContextError, Result, Skill
from naim_skill._operations import OPERATIONS
from naim_skill.testing import FakeContext, UndeclaredEffectError, context_for


class Greeting(Skill):
    skill_id = "greeting"
    effects = frozenset({"read", "write"})

    def validate(self, args):
        return None if args.get("name") else "Кого приветствовать?"

    def execute(self, args, ctx):
        ctx.progress("Пишу", 50)
        written = ctx.files.write_text("g", "hello.txt", f"Hello {args['name']}")
        return {"text": ctx.files.read_text("g", "hello.txt"),
                "size": written["size"]}

    def summarize(self, data):
        return data["text"]


class ResultTests(unittest.TestCase):
    def test_unknown_status(self):
        with self.assertRaises(ValueError):
            Result(status="done")

    def test_data_must_be_a_dictionary(self):
        with self.assertRaises(TypeError):
            Result(status="ok", data=[1])

    def test_json_data_only(self):
        with self.assertRaises(TypeError):
            Result(status="ok", data={"value": object()}).to_json()
        with self.assertRaises(ValueError):
            Result(status="ok", data={"value": float("nan")}).to_json()


class SkillTemplateTests(unittest.TestCase):
    def test_needs_input(self):
        result = Greeting().run({}, context_for(Greeting))
        self.assertEqual(result.status, "needs_input")
        self.assertEqual(result.message, "Кого приветствовать?")

    def test_ok_with_evidence_and_summary(self):
        ctx = context_for(Greeting, files={"g": {}})
        result = Greeting().run({"name": "NAIM"}, ctx)
        self.assertEqual(result.status, "ok")
        self.assertEqual(result.data, {"text": "Hello NAIM", "size": 10})
        self.assertEqual(result.message, "Hello NAIM")
        self.assertEqual(len(result.evidence), 2)
        self.assertEqual(ctx.channel.progress_events, [("Пишу", 50)])
        self.assertEqual(ctx.channel.files["g"]["hello.txt"], b"Hello NAIM")

    def test_abstract_execute(self):
        with self.assertRaises(TypeError):
            Skill()


class FakeContextTests(unittest.TestCase):
    def test_undeclared_effect(self):
        class Reader(Skill):
            skill_id = "reader"
            effects = frozenset({"read"})

            def execute(self, args, ctx):
                ctx.files.write_text("g", "x", "y")
                return {}

        with self.assertRaises(UndeclaredEffectError):
            Reader().run({}, context_for(Reader, files={"g": {}}))

    def test_missing_file_is_a_context_error(self):
        ctx = FakeContext(files={"g": {}})
        with self.assertRaises(ContextError):
            ctx.files.read_bytes("g", "absent.pdf")

    def test_files_list(self):
        ctx = FakeContext(files={"g": {"a/1.csv": "x", "a/2.csv": "yy",
                                       "b.csv": ""}})
        self.assertEqual(ctx.files.list("g", "a"),
                         [{"path": "a/1.csv", "size": 1},
                          {"path": "a/2.csv", "size": 2}])

    def test_knowledge(self):
        ctx = FakeContext(knowledge=[{"id": "k1", "text": "Склад в Риге"}])
        self.assertEqual(ctx.knowledge.search("риге")[0]["id"], "k1")
        self.assertEqual(ctx.knowledge.read("k1")["text"], "Склад в Риге")
        # Writing to the plane Knowledge Vault is not a program operation yet.
        self.assertFalse(hasattr(ctx.knowledge, "put"))
        self.assertNotIn("knowledge.put", OPERATIONS)

    def test_time_and_random_come_from_the_context(self):
        moment = datetime(2026, 11, 26, 10, 0, tzinfo=timezone.utc)
        ctx = FakeContext(now=moment, random_values=[0.25])
        self.assertEqual(ctx.now(), moment)
        self.assertEqual(ctx.random(), 0.25)

    def test_progress_is_bounded(self):
        ctx = FakeContext()
        ctx.progress("x" * 500, 250)
        stage, percent = ctx.channel.progress_events[0]
        self.assertEqual((len(stage), percent), (200, 100))

    def test_context_has_no_hidden_channel_access(self):
        self.assertIsInstance(FakeContext(), Context)


if __name__ == "__main__":
    unittest.main()

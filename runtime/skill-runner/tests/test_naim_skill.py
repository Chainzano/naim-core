"""Tests of the naim_skill base package and its test context."""

from __future__ import annotations

import unittest
from datetime import datetime, timedelta, timezone

from naim_skill import Context, ContextError, Result, Skill
from naim_skill._operations import MAX_READ_BYTES, OPERATIONS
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

    def test_read_bytes_in_parts(self):
        data = bytes(range(256)) * (5 * 1024 * 1024 // 256 + 3)
        ctx = FakeContext(files={"g": {"big.bin": data}})
        self.assertEqual(ctx.files.read_bytes("g", "big.bin"), data)
        self.assertEqual(
            [(args["offset"], args["length"]) for op, args in ctx.channel.calls],
            [(0, MAX_READ_BYTES), (MAX_READ_BYTES, MAX_READ_BYTES),
             (2 * MAX_READ_BYTES, MAX_READ_BYTES)])
        self.assertEqual(ctx.files.read_bytes("g", "big.bin", offset=10,
                                              length=4), data[10:14])
        for offset, length in ((-1, 4), (0, 0), (0, MAX_READ_BYTES + 1),
                               (True, 4)):
            with self.assertRaises((TypeError, ValueError)):
                ctx.files.read_bytes("g", "big.bin", offset=offset,
                                     length=length)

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

    def test_skill_data_operations(self):
        self.assertEqual(
            {name: (OPERATIONS[name].effect, OPERATIONS[name].group)
             for name in ("knowledge.get", "knowledge.put",
                          "knowledge.delete")},
            {"knowledge.get": ("read", "knowledge"),
             "knowledge.put": ("write", "knowledge"),
             "knowledge.delete": ("write", "knowledge")})

    def test_skill_data(self):
        ctx = FakeContext()
        first = ctx.knowledge.put("город", {"name": "Рига"}, title="Город")
        self.assertTrue(first["created"])
        stored = ctx.knowledge.get("город")
        self.assertEqual((stored["value"], stored["title"],
                          stored["versionId"]),
                         ({"name": "Рига"}, "Город", first["versionId"]))
        second = ctx.knowledge.put("город", "Вильнюс",
                                   expected_version_id=first["versionId"])
        self.assertFalse(second["created"])
        with self.assertRaisesRegex(ContextError, "version_conflict"):
            ctx.knowledge.put("город", 1,
                              expected_version_id=first["versionId"])
        with self.assertRaisesRegex(ContextError, "version_conflict"):
            ctx.knowledge.put("город", 1, expected_version_id="")
        self.assertEqual(ctx.knowledge.delete("город"), {"deleted": True})
        self.assertIsNone(ctx.knowledge.get("город"))
        self.assertEqual(ctx.knowledge.delete("город"), {"deleted": False})
        self.assertTrue(ctx.knowledge.put("город", 1,
                                          expected_version_id="")["created"])
        self.assertEqual([op for op, _ in ctx.channel.calls],
                         ["knowledge.put", "knowledge.get", "knowledge.put",
                          "knowledge.put", "knowledge.put",
                          "knowledge.delete", "knowledge.get",
                          "knowledge.delete", "knowledge.put"])

    def test_skill_data_limits(self):
        ctx = FakeContext()
        for key in ("", "k" * 129, "a\nb"):
            with self.assertRaisesRegex(ContextError, "invalid_key"):
                ctx.knowledge.put(key, 1)
        ctx.knowledge.put("k" * 128, 1)
        with self.assertRaisesRegex(ContextError, "value_too_large"):
            ctx.knowledge.put("big", "x" * (64 * 1024))
        with self.assertRaisesRegex(ContextError, "invalid_arguments"):
            ctx.knowledge.put("t", 1, title="я" * 201)
        with self.assertRaisesRegex(ContextError, "invalid_arguments"):
            ctx.knowledge.put("t", 1, expires_in_seconds=59)
        with self.assertRaises(TypeError):
            ctx.knowledge.put("t", 1, expires_in_seconds=True)
        ctx.knowledge.put("soon", 1, expires_in_seconds=60)
        ctx.channel.now += timedelta(seconds=60)
        self.assertIsNone(ctx.knowledge.get("soon"))
        for index in range(999):
            ctx.knowledge.put(f"key-{index}", index)
        with self.assertRaisesRegex(ContextError, "quota_exceeded"):
            ctx.knowledge.put("one-more", 1)
        self.assertFalse(ctx.knowledge.put("key-0", "new")["created"])

    def test_skill_data_needs_the_write_effect(self):
        class Reader(Skill):
            skill_id = "reader"
            effects = frozenset({"read"})

            def execute(self, args, ctx):
                ctx.knowledge.put("k", 1)
                return {}

        self.assertIsNone(context_for(Reader).knowledge.get("k"))
        with self.assertRaises(UndeclaredEffectError):
            Reader().run({}, context_for(Reader))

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


class ServiceContextTests(unittest.TestCase):
    """ctx.service.get reads a JSON service of the plane (effect read)."""

    def test_service_get_reaches_the_service_with_text_params(self):
        from naim_skill import Skill
        from naim_skill.testing import context_for

        class PodsSkill(Skill):
            skill_id = "pods"
            effects = frozenset({"read"})

            def execute(self, args, ctx):
                return ctx.service.get("sampleapp", "/v1/skill-proxy/pods",
                                       {"namespace": args["namespace"]})

        seen = []
        ctx = context_for(PodsSkill, services={
            "sampleapp": lambda path, params: seen.append((path, params)) or {"items": [1, 2]}})
        result = PodsSkill().run({"namespace": "demo"}, ctx)
        self.assertEqual(result.status, "ok")
        self.assertEqual(result.data, {"items": [1, 2]})
        self.assertEqual(seen, [("/v1/skill-proxy/pods", {"namespace": "demo"})])
        self.assertEqual(ctx.channel.calls[0][0], "service.get")

    def test_service_get_needs_the_read_effect_and_text_params(self):
        from naim_skill._operations import CTX_GROUPS, operation
        from naim_skill.testing import FakeContext, UndeclaredEffectError

        self.assertIn("service", CTX_GROUPS)
        self.assertEqual((operation("service.get").effect,
                          operation("service.get").group), ("read", "service"))
        ctx = FakeContext(effects={"none"}, services={"sampleapp": lambda p, q: {}})
        with self.assertRaises(UndeclaredEffectError):
            ctx.service.get("sampleapp", "/x")
        ctx = FakeContext(effects={"read"}, services={"sampleapp": lambda p, q: {}})
        with self.assertRaises(TypeError):
            ctx.service.get("sampleapp", "/x", {"limit": 5})


class EgressTests(unittest.TestCase):
    """In a review run, test pages answer only the declared public reads."""

    TEMPLATE = {"method": "GET", "url": "https://wttr.in/{place}?format=j1",
                "args": {"place": {"maxChars": 40}}}

    def tearDown(self):
        from naim_skill import testing
        testing._EGRESS = None

    def test_declared_url_is_answered_and_other_urls_are_refused(self):
        from naim_skill import testing

        testing.declare_egress([self.TEMPLATE])
        page = {"url": "https://wttr.in/Gda%C5%84sk?format=j1", "text": "{}"}
        other = {"url": "https://example.org/", "text": ""}
        ctx = FakeContext(effects={"network"}, http={
            page["url"]: page, other["url"]: other,
            "https://wttr.in/a%2Fb?format=j1": other,
            "https://wttr.in/Gdansk?format=j1&x=1": other})
        self.assertEqual(ctx.http.get(page["url"])["text"], "{}")
        for url in ("https://example.org/", "https://wttr.in/a%2Fb?format=j1",
                    "https://wttr.in/Gdansk?format=j1&x=1",
                    "http://wttr.in/Gdansk?format=j1", "https://wttr.in/..?format=j1",
                    "https://WTTR.IN/Gdansk?format=j1"):
            with self.assertRaises(ContextError) as error:
                ctx.http.get(url)
            self.assertIn("egress_not_declared", str(error.exception))

    def test_test_page_has_the_live_result_shape(self):
        ctx = FakeContext(effects={"network"}, http={
            "https://example.org/a": {"text": "x"},
            "https://example.org/b": {"status_code": 200, "text": "x"},
            "https://example.org/c": {"error": "fetch_failed"}})
        self.assertEqual(ctx.http.get("https://example.org/a"),
                         {"url": "https://example.org/a", "finalUrl": "https://example.org/a",
                          "contentType": "text/html", "title": None, "text": "x",
                          "truncated": False})
        # A status code is not part of a live result (live 2026-12-14: a skill
        # read response["status_code"] and failed with KeyError).
        with self.assertRaises(AssertionError) as error:
            ctx.http.get("https://example.org/b")
        self.assertIn("status_code", str(error.exception))
        with self.assertRaises(ContextError) as failed:
            ctx.http.get("https://example.org/c")
        self.assertIn("fetch_failed", str(failed.exception))

    def test_without_a_review_run_any_test_page_is_answered(self):
        ctx = FakeContext(effects={"network"},
                          http={"https://example.org/": {"text": "x"}})
        self.assertEqual(ctx.http.get("https://example.org/")["text"], "x")

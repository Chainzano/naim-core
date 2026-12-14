"""Skill egress grant tests: one device grant, exact URL templates (synthetic data)."""

import copy
import json
import secrets
import sys
import tempfile
import time
import unittest
from dataclasses import replace
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "runtime/egress"))
sys.path.insert(0, str(ROOT / "tests/egress"))
from policy import Denied, ReleasePolicy
from server import Broker
from skill_grant import SkillEgressTemplate
from transport import Document
from test_outbound import ISSUERS, native_permit, sign

PACKAGE = "a" * 64
WEATHER = {"method": "GET", "url": "https://wttr.in/{place}?format=j1", "args": {"place": {"maxChars": 100}}}


def grant_operation(**changes):
    operation = {"kind": "skill.egress_grant", "skillId": "weather-now", "packageSha256": PACKAGE,
                 "egress": [copy.deepcopy(WEATHER)],
                 "expiresAtEpochMs": int(time.time() * 1000) + 30 * 24 * 3600 * 1000, "ratePerHour": 3}
    operation.update(changes)
    return operation


def grant(**changes):
    return native_permit(grant_operation(**changes), "conversation_operation_request")


def call(envelope, url, **changes):
    authorization = {"skillGrant": envelope, "skillId": "weather-now", "packageSha256": PACKAGE}
    authorization.update(changes)
    return {"authorization": authorization, "operation": {"kind": "public.fetch", "url": url}}


class TemplateTests(unittest.TestCase):
    def test_exact_match_and_values(self):
        template = SkillEgressTemplate(WEATHER)
        for url in ("https://wttr.in/Gdansk?format=j1", "https://wttr.in/%D0%93%D0%B4%D0%B0%D0%BD%D1%8C%D1%81%D0%BA?format=j1",
                    "https://wttr.in/New%20York?format=j1"):
            self.assertTrue(template.matches(url), url)
        for url in ("https://wttr.in/Gdansk?format=j2", "https://wttr.in/Gdansk?format=j1&x=1",
                    "https://wttr.in/Gdansk", "http://wttr.in/Gdansk?format=j1",
                    "https://evil.example/Gdansk?format=j1", "https://wttr.in.evil.example/Gdansk?format=j1",
                    "https://wttr.in:8443/Gdansk?format=j1", "https://user@wttr.in/Gdansk?format=j1",
                    "https://wttr.in/Gdansk/x?format=j1", "https://wttr.in/a%2Fb?format=j1",
                    "https://wttr.in/a%3Fb?format=j1", "https://wttr.in/%20Gdansk?format=j1",
                    "https://wttr.in/" + "a" * 101 + "?format=j1", "https://wttr.in/?format=j1",
                    "https://wttr.in/Gdansk?format=j1&format=j1", "https://wttr.in/Gdansk?format=j1#x",
                    "https://wttr.in/Gd%61nsk?format=j1", "https://wttr.in/a%00b?format=j1",
                    "https://wttr.in/%FF?format=j1", "https://wttr.in/..?format=j1",
                    "https://wttr.in/.?format=j1", "https://wttr.in/...?format=j1",
                    "https://WTTR.IN/Gdansk?format=j1", "https://Wttr.in/Gdansk?format=j1"):
            self.assertFalse(template.matches(url), url)

    def test_query_places(self):
        template = SkillEgressTemplate({"method": "GET", "url": "https://api.example.com/v1/forecast?city={city}&units=metric",
                                        "args": {"city": {"maxChars": 40}}})
        self.assertTrue(template.matches("https://api.example.com/v1/forecast?units=metric&city=New+York"))
        self.assertFalse(template.matches("https://api.example.com/v1/forecast?units=metric&city=a%26b%3Dc"))
        self.assertFalse(template.matches("https://api.example.com/v1/forecast?units=imperial&city=Oslo"))

    def test_invalid_templates(self):
        for value in ({**WEATHER, "method": "POST"}, {**WEATHER, "url": "http://wttr.in/{place}"},
                      {**WEATHER, "url": "https://{place}.example.com/"}, {**WEATHER, "url": "https://wttr.in/x{place}"},
                      {**WEATHER, "url": "https://127.0.0.1/{place}"}, {**WEATHER, "url": "https://wttr.in/{place}#{place}"},
                      {**WEATHER, "args": {}}, {**WEATHER, "args": {"place": {"maxChars": 1000}}},
                      {**WEATHER, "url": "https://wttr.in/{place}/{place}"}, {**WEATHER, "args": {"place": {}, "other": {"maxChars": 3}}},
                      {**WEATHER, "url": "https://wttr.in/{place}?{place}=1"}, {**WEATHER, "extra": True}):
            with self.subTest(value=value), self.assertRaises(Denied):
                SkillEgressTemplate(value)


class GrantPolicyTests(unittest.TestCase):
    def test_grant_is_verified_and_bound(self):
        policy = ReleasePolicy(ISSUERS)
        authority, templates = policy.verify_skill_grant(grant(), "weather-now", PACKAGE)
        self.assertEqual((authority["skillId"], authority["packageSha256"]), ("weather-now", PACKAGE))
        self.assertTrue(templates[0].matches("https://wttr.in/Oslo?format=j1"))
        with self.assertRaisesRegex(Denied, "skill_grant_mismatch"):
            policy.verify_skill_grant(grant(), "weather-now", "b" * 64)
        with self.assertRaisesRegex(Denied, "skill_grant_mismatch"):
            policy.verify_skill_grant(grant(), "other-skill", PACKAGE)

    def test_grant_limits(self):
        policy = ReleasePolicy(ISSUERS)
        now = int(time.time() * 1000)
        for changes, code in (({"expiresAtEpochMs": now + 367 * 24 * 3600 * 1000}, "invalid_skill_grant"),
                              ({"ratePerHour": 0}, "invalid_skill_grant"), ({"ratePerHour": 1000}, "invalid_skill_grant"),
                              ({"egress": []}, "invalid_skill_grant"), ({"extra": 1}, "invalid_skill_grant"),
                              ({"skillId": "Bad_Id"}, "invalid_skill_grant")):
            with self.subTest(changes=changes), self.assertRaisesRegex(Denied, code):
                policy.verify_skill_grant(grant(**changes), "weather-now", PACKAGE)
        later = ReleasePolicy(ISSUERS, clock=lambda: time.time() + 31 * 24 * 3600)
        with self.assertRaisesRegex(Denied, "skill_grant_expired"):
            later.verify_skill_grant(grant(), "weather-now", PACKAGE)
        no_fetch = {"test-client-device": replace(ISSUERS["test-client-device"], operations=frozenset({"public.search"}))}
        with self.assertRaisesRegex(Denied, "operation_not_allowed"):
            ReleasePolicy(no_fetch).verify_skill_grant(grant(), "weather-now", PACKAGE)

    def test_grant_is_not_a_call_release_and_a_call_release_is_not_a_grant(self):
        policy = ReleasePolicy(ISSUERS)
        with self.assertRaises(Denied):
            policy.verify(grant(), {"kind": "public.fetch", "url": "https://wttr.in/Oslo?format=j1"})
        with self.assertRaisesRegex(Denied, "invalid_skill_grant"):
            policy.verify_skill_grant(native_permit({"kind": "public.fetch", "url": "https://wttr.in/Oslo?format=j1"}), "weather-now", PACKAGE)
        two = native_permit(grant_operation())["meshApproval"]
        release = two["payload"]["approval"]["egressRelease"]
        release["operations"].append({"kind": "public.fetch", "url": "https://evil.example/x"})
        decision = json.loads(two["payload"]["argument"])
        decision["dataRelease"] = copy.deepcopy(release)
        two["payload"]["argument"] = json.dumps(decision)
        with self.assertRaisesRegex(Denied, "invalid_skill_grant"):
            policy.verify_skill_grant(sign(two), "weather-now", PACKAGE)

    def test_changed_grant_after_signature_is_denied(self):
        proof = grant()["meshApproval"]
        proof["payload"]["approval"]["egressRelease"]["operations"][0]["egress"][0]["url"] = "https://evil.example/{place}"
        with self.assertRaises(Denied):
            ReleasePolicy(ISSUERS).verify_skill_grant({"meshApproval": proof}, "weather-now", PACKAGE)


class GrantBrokerTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        owner = self
        class Reader:
            def get(_, url, control=None, redirects=True):
                owner.hits.append((url, redirects))
                return Document(url, "application/json", b'{"ok": true}')
        self.hits = []
        self.broker = Broker(ReleasePolicy(ISSUERS), self.temp.name, Reader())

    def tearDown(self):
        self.broker.close()
        self.temp.cleanup()

    def test_declared_reads_run_many_times_without_redirects(self):
        envelope = grant()
        for city in ("Oslo", "Gdansk"):
            result = self.broker.execute(call(envelope, f"https://wttr.in/{city}?format=j1"))
            self.assertEqual(result["url"], f"https://wttr.in/{city}?format=j1")
        self.assertEqual(self.hits, [("https://wttr.in/Oslo?format=j1", False), ("https://wttr.in/Gdansk?format=j1", False)])

    def test_undeclared_reads_and_wrong_binding_are_denied(self):
        envelope = grant()
        for payload, code in ((call(envelope, "https://example.com/x"), "egress_not_declared"),
                              (call(envelope, "https://wttr.in/Oslo?format=j1&secret=1"), "egress_not_declared"),
                              (call(envelope, "https://wttr.in/Oslo?format=j1", packageSha256="b" * 64), "skill_grant_mismatch"),
                              (call(envelope, "https://wttr.in/Oslo?format=j1", skillId="other"), "skill_grant_mismatch"),
                              (call(envelope, "https://wttr.in/Oslo?format=j1", skillId=None), "skill_grant_mismatch"),
                              (call(envelope, "https://wttr.in/Oslo?format=j1", packageSha256=None), "skill_grant_mismatch"),
                              (call(envelope, "https://wttr.in/Oslo?format=j1", skillId=None, packageSha256=None),
                               "skill_grant_mismatch"),
                              (call(envelope, "https://wttr.in/..?format=j1"), "egress_not_declared"),
                              ({"authorization": call(envelope, "x")["authorization"],
                                "operation": {"kind": "public.search", "query": "x", "searchKind": "web", "limit": 1}},
                               "invalid_skill_grant_operation")):
            with self.subTest(code=code), self.assertRaisesRegex(Denied, code):
                self.broker.execute(payload)
        self.assertEqual(self.hits, [])

    def test_grant_read_is_audited_as_skill_fetch(self):
        self.broker.execute(call(grant(), "https://wttr.in/Oslo?format=j1"))
        rows = [json.loads(line) for line in (Path(self.temp.name) / "audit.jsonl").read_text().splitlines()]
        reads = [row for row in rows if row["kind"] == "skill.fetch"]
        self.assertEqual(len(reads), 1)
        self.assertEqual(len(reads[0]["skill"]), 64)
        self.assertNotIn("Oslo", json.dumps(rows))

    def test_rate_limit(self):
        envelope = grant()
        for _ in range(3):
            self.broker.execute(call(envelope, "https://wttr.in/Oslo?format=j1"))
        with self.assertRaisesRegex(Denied, "skill_grant_rate_limited"):
            self.broker.execute(call(envelope, "https://wttr.in/Oslo?format=j1"))

    def test_revoked_grant_is_denied(self):
        envelope = grant()
        self.broker.execute(call(envelope, "https://wttr.in/Oslo?format=j1"))
        self.assertEqual(self.broker.execute({"authorization": {"releases": [envelope]},
                                              "operation": {"kind": "public.revoke"}})["revoked"], True)
        with self.assertRaisesRegex(Denied, "release_cancelled"):
            self.broker.execute(call(envelope, "https://wttr.in/Oslo?format=j1"))
        other = grant()
        self.broker.execute(call(other, "https://wttr.in/Oslo?format=j1"))


if __name__ == "__main__":
    unittest.main()

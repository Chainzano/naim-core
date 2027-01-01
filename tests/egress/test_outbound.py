"""Outbound policy and real-socket transport regression tests (synthetic data)."""

import copy
from contextlib import contextmanager
from dataclasses import replace
import base64
import http.client
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import importlib.util
import json
import os
from pathlib import Path
import secrets
import sqlite3
import socket
import sys
import tempfile
import threading
import time
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "runtime/egress"))
from policy import Denied, Issuer, ReleasePolicy, canonical, digest, load_issuers, public_address, public_url, resolve_public
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import padding, rsa
from server import Broker, Server
from transport import Document, PinnedReader, PublicReader


KEY = rsa.generate_private_key(public_exponent=65537, key_size=2048)
PUBLIC = KEY.public_key().public_bytes(serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
ISSUERS = {"test-client-device": Issuer(PUBLIC, "test-owner", "test-plane", frozenset({"public.fetch", "public.search"}), "head-device-not-authorized-to-sign")}


def sign(proof):
    unsigned = {key: value for key, value in proof.items() if key not in {"signature", "signatureAlgorithm", "signedByDeviceId"}}
    proof["signature"] = base64.b64encode(KEY.sign(canonical(unsigned), padding.PSS(mgf=padding.MGF1(hashes.SHA256()), salt_length=32), hashes.SHA256())).decode("ascii")
    return {"meshApproval": proof}


def permit(operation, **changes):
    release = {"version": 1, "principal": "test-owner", "plane": "test-plane",
               "task": "synthetic-task", "nonce": secrets.token_hex(16), "operations": [copy.deepcopy(operation)]}
    timestamp = changes.pop("createdAtEpochMs", int(time.time() * 1000))
    release.update(changes)
    proof = {"schema": "maglev.mesh.capability.v1", "sourceDeviceId": "test-client-device",
             "targetDeviceId": "head-device-not-authorized-to-sign", "createdAtEpochMs": timestamp,
             "capability": "action_approval_response", "signedByDeviceId": "test-client-device",
             "signatureAlgorithm": "rsa-pss-sha256-envelope-v1",
             "payload": {"approved": True, "approval": {"id": "exact-consent", "type": "tool_plan", "egressRelease": release}}}
    return sign(proof)


def native_permit(operation, capability="workspace_operation_request"):
    proof = permit(operation)["meshApproval"]
    proof["capability"] = capability
    proof["payload"]["operation"] = "model_approval_decide"
    proof["payload"]["approval"]["type"] = "native_tool"
    decision = {"conversationId": "native-conversation-id", "callRef": "model-1:" + "c" * 256,
                "decisionId": "native-decision-id", "decision": "approve", "expectedRevision": "0",
                "dataRelease": copy.deepcopy(proof["payload"]["approval"]["egressRelease"])}
    proof["payload"]["argument"] = json.dumps(decision, ensure_ascii=False)
    return sign(proof)


class PolicyTests(unittest.TestCase):
    def test_conversation_release_without_workspace_and_without_admin(self):
        operation = {"kind": "public.fetch", "url": "https://example.com/page"}
        original = native_permit(operation, "conversation_operation_request")["meshApproval"]
        issuer = replace(ISSUERS["test-client-device"], role="surface")
        policy = ReleasePolicy({"test-client-device": issuer})
        self.assertEqual(policy.verify(sign(original), operation)["operation"], operation)
        explicit = copy.deepcopy(original)
        explicit["payload"].update(workspaceId=".", taskBindingId="")
        self.assertEqual(policy.verify(sign(explicit), operation)["principal"], "test-owner")
        for patch in ({"workspaceId": "other"}, {"taskBindingId": "invented-task"},
                      {"principalId": "other-user"}, {"sourceDeviceId": "other-device"},
                      {"workspaceId": None}, {"taskBindingId": None}):
            forged = copy.deepcopy(original)
            forged["payload"].update(patch)
            with self.subTest(patch=patch), self.assertRaisesRegex(Denied, "invalid_native_approval"):
                policy.verify(sign(forged), operation)

    def test_native_signed_decision_releases_only_the_displayed_operation(self):
        operation = {"kind": "public.fetch", "url": "https://example.com/page"}
        proof = native_permit(operation)
        result = ReleasePolicy(ISSUERS).verify(proof, operation)
        self.assertEqual(result["operation"], operation)
        self.assertEqual(result["principal"], "test-owner")
        changed = dict(operation, url="https://example.com/other")
        with self.assertRaisesRegex(Denied, "operation_mismatch"):
            ReleasePolicy(ISSUERS).verify(proof, changed)

    def test_native_contradictory_or_ambiguous_signed_decisions_are_denied(self):
        operation = {"kind": "public.fetch", "url": "https://example.com/page"}
        original = native_permit(operation)["meshApproval"]
        changes = []
        for patch in ({"decision": "deny"}, {"expectedRevision": "01"},
                      {"approved": True}, {"callRef": ""},
                      {"dataRelease": dict(original["payload"]["approval"]["egressRelease"], version=True)}):
            proof = copy.deepcopy(original)
            decision = json.loads(proof["payload"]["argument"])
            decision.update(patch)
            proof["payload"]["argument"] = json.dumps(decision)
            changes.append(proof)
        wrong_operation = copy.deepcopy(original)
        wrong_operation["payload"]["operation"] = "model_submit"
        changes.append(wrong_operation)
        duplicate = copy.deepcopy(original)
        duplicate["payload"]["argument"] = duplicate["payload"]["argument"][:-1] + ',"decision":"approve"}'
        changes.append(duplicate)
        for proof in changes:
            with self.subTest(argument=proof["payload"]["argument"]), self.assertRaisesRegex(Denied, "invalid_native_approval"):
                ReleasePolicy(ISSUERS).verify(sign(proof), operation)
    def test_boolean_is_not_a_release_protocol_version(self):
        operation = {"kind": "public.fetch", "url": "https://example.com/page"}
        with self.assertRaisesRegex(Denied, "invalid_authority"):
            ReleasePolicy(ISSUERS).verify(permit(operation, version=True), operation)
    def setUp(self):
        self.policy = ReleasePolicy(ISSUERS)
        self.fetch = {"kind": "public.fetch", "url": "https://example.com/public"}

    def test_exact_release_is_accepted(self):
        self.assertEqual(self.policy.verify(permit(self.fetch), self.fetch)["task"], "synthetic-task")

    def test_non_admin_surface_releases_only_its_pinned_principal_and_operations(self):
        issuer = replace(ISSUERS["test-client-device"], role="surface")
        policy = ReleasePolicy({"test-client-device": issuer})
        self.assertEqual(policy.verify(permit(self.fetch), self.fetch)["principal"], "test-owner")
        with self.assertRaisesRegex(Denied, "invalid_authority"):
            policy.verify(permit(self.fetch, principal="foreign-owner"), self.fetch)
        no_release = replace(issuer, operations=frozenset())
        with self.assertRaisesRegex(Denied, "operation_not_allowed"):
            ReleasePolicy({"test-client-device": no_release}).verify(permit(self.fetch), self.fetch)
        forged_role = permit(self.fetch)
        forged_role["meshApproval"]["payload"]["role"] = "admin"
        with self.assertRaisesRegex(Denied, "invalid_signature"):
            policy.verify(forged_role, self.fetch)

    def test_task_and_reason_do_not_authorize(self):
        for authorization in ({}, {"task": "synthetic-task", "reason": "needed for user"}):
            with self.subTest(authorization=authorization), self.assertRaises(Denied):
                self.policy.verify(authorization, self.fetch)

    def test_changed_query_or_destination_is_denied(self):
        authorization = permit(self.fetch)
        for url in ("https://other.example.com/public", "https://example.com/public?data=synthetic-private-canary"):
            with self.subTest(url=url), self.assertRaisesRegex(Denied, "operation_mismatch"):
                self.policy.verify(authorization, {"kind": "public.fetch", "url": url})

    def test_even_signed_file_body_header_and_generic_adapter_are_denied(self):
        for field in ("body", "file", "headers", "method", "proxy", "destination", "parameters"):
            operation = {**self.fetch, field: "synthetic-private-canary"}
            with self.subTest(field=field), self.assertRaisesRegex(Denied, "unexpected_outbound_field"):
                self.policy.verify(permit(operation), operation)
        operation = {"kind": "external.post", "url": "https://example.com/"}
        with self.assertRaises(Denied):
            self.policy.verify(permit(operation), operation)

    def test_owner_task_plane_expiry_and_source_are_checked(self):
        for changes in ({"principal": "other"}, {"plane": "other"}, {"task": ""},
                        {"createdAtEpochMs": int((time.time() - 121) * 1000)},
                        {"createdAtEpochMs": int((time.time() + 30) * 1000)},
                        {"sources": [{"release": "owner_public_input"}]}):
            with self.subTest(changes=changes), self.assertRaises(Denied):
                self.policy.verify(permit(self.fetch, **changes), self.fetch)

    def test_forged_signature_is_rejected(self):
        authorization = permit(self.fetch)
        operation = authorization["meshApproval"]["payload"]["approval"]["egressRelease"]["operations"][0]
        operation["url"] += "?private=data"
        with self.assertRaisesRegex(Denied, "invalid_signature"):
            self.policy.verify(authorization, operation)

    def test_signed_denial_and_other_mesh_message_do_not_grant_release(self):
        proof = permit(self.fetch)["meshApproval"]
        proof["payload"]["approved"] = False
        with self.assertRaisesRegex(Denied, "explicit_device_approval_required"):
            self.policy.verify(sign(proof), self.fetch)
        proof["payload"]["approved"] = True
        proof["capability"] = "chat"
        with self.assertRaisesRegex(Denied, "invalid_device_proof"):
            self.policy.verify(sign(proof), self.fetch)

    def test_head_or_untrusted_device_key_cannot_sign(self):
        proof = permit(self.fetch)["meshApproval"]
        proof["sourceDeviceId"] = "head-device-not-authorized-to-sign"
        proof["signedByDeviceId"] = proof["sourceDeviceId"]
        with self.assertRaisesRegex(Denied, "unknown_issuer"):
            self.policy.verify(sign(proof), self.fetch)

    def test_recipient_role_revocation_and_registry_failure_are_denied(self):
        proof = permit(self.fetch)["meshApproval"]
        proof["targetDeviceId"] = "another-head"
        with self.assertRaisesRegex(Denied, "invalid_device_proof"):
            self.policy.verify(sign(proof), self.fetch)
        for changed in (replace(ISSUERS["test-client-device"], revoked=True),
                        replace(ISSUERS["test-client-device"], role="viewer")):
            with self.assertRaisesRegex(Denied, "unknown_issuer"):
                ReleasePolicy({"test-client-device": changed}).verify(permit(self.fetch), self.fetch)
        def unavailable():
            raise OSError("synthetic inaccessible registry")
        with self.assertRaisesRegex(Denied, "issuer_registry_unavailable"):
            ReleasePolicy({}, issuer_loader=unavailable).verify(permit(self.fetch), self.fetch)

    def test_url_bypass_forms_are_rejected(self):
        for value in ("http://127.0.0.1/", "http://2130706433/", "http://0x7f000001/", "http://0177.0.0.1/",
                      "http://[::1]/", "http://[::ffff:127.0.0.1]/", "http://user:pass@example.com/",
                      "http://example.com:1234/", "file:///etc/passwd", "https://example.com\\@127.0.0.1/",
                      "https://example.com/\nsecret", "http://metadata.google.internal/", "http://local.local/"):
            with self.subTest(url=value), self.assertRaises(Denied):
                public_url(value)

    def test_all_dns_answers_checked(self):
        def resolve(*args, **kwargs):
            return [(socket.AF_INET, socket.SOCK_STREAM, 6, "", ("93.184.216.34", 443)),
                    (socket.AF_INET6, socket.SOCK_STREAM, 6, "", ("::1", 443, 0, 0))]
        with self.assertRaisesRegex(Denied, "non_public_dns_answer"):
            resolve_public("example.com", 443, resolve)

    def test_metadata_private_ipv6_transition_and_multicast_are_denied(self):
        for value in ("169.254.169.254", "100.100.100.200", "100.64.0.1", "10.1.2.3", "172.16.0.1",
                      "192.168.1.1", "0.0.0.0", "224.0.0.1", "::1", "fc00::1", "fe80::1", "ff02::1",
                      "::ffff:8.8.8.8", "64:ff9b::7f00:1", "2002:7f00:1::", "2001::1"):
            with self.subTest(address=value):
                self.assertFalse(public_address(value))
        self.assertTrue(public_address("93.184.216.34"))
        self.assertTrue(public_address("2606:4700:4700::1111"))


class CanaryHandler(BaseHTTPRequestHandler):
    hits = []

    def do_GET(self):
        self.server.hits.append((self.path, self.headers.get("Host")))
        if self.path == "/redirect-private":
            self.send_response(302)
            self.send_header("Location", "http://private.example.com/stolen")
            self.end_headers()
        elif self.path == "/busy-once" and not self.server.busy_sent:
            self.server.busy_sent = True
            self.send_response(503)
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif self.path in {"/busy", "/missing"}:
            self.send_response(503 if self.path == "/busy" else 404)
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif self.path == "/redirect-public":
            self.send_response(302)
            self.send_header("Location", "http://next.example.com/ok")
            self.end_headers()
        else:
            data = b"synthetic public response"
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

    def log_message(self, *_):
        pass


class SocketTransportTests(unittest.TestCase):
    def setUp(self):
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), CanaryHandler)
        self.server.hits = []
        self.server.busy_sent = False
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()
        self.resolutions = []
        self.connections = []
        owner = self

        class SyntheticSocket(socket.socket):
            def connect(sock, address):
                owner.connections.append(address)
                # Redirect only the already approved public address to our
                # local canary. No test contacts a public network service.
                if address != ("93.184.216.34", 80):
                    raise AssertionError("transport attempted an unapproved address")
                return super().connect(owner.server.server_address)

        self.reader = PinnedReader(resolver=self.resolve, connect=SyntheticSocket)

    def resolve(self, host, port, **kwargs):
        self.resolutions.append(host)
        ip = "127.0.0.1" if host == "private.example.com" else "93.184.216.34"
        return [(socket.AF_INET, socket.SOCK_STREAM, 6, "", (ip, port))]

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()

    def test_allowed_public_read_uses_pinned_socket_and_correct_host(self):
        self.assertEqual(self.reader.get("http://example.com/ok").body, b"synthetic public response")
        self.assertEqual(self.resolutions, ["example.com"])
        self.assertEqual(self.connections, [("93.184.216.34", 80)])
        self.assertEqual(self.server.hits, [("/ok", "example.com")])

    def test_transient_upstream_status_is_retried_once(self):
        self.assertEqual(self.reader.get("http://example.com/busy-once").body, b"synthetic public response")
        self.assertEqual(self.server.hits, [("/busy-once", "example.com")] * 2)
        self.assertEqual(self.resolutions, ["example.com"] * 2)

    def test_upstream_status_fails_after_one_retry(self):
        with self.assertRaisesRegex(Denied, "upstream_status"):
            self.reader.get("http://example.com/busy")
        self.assertEqual(len(self.server.hits), 2)

    def test_permanent_upstream_status_is_not_retried(self):
        with self.assertRaisesRegex(Denied, "upstream_status"):
            self.reader.get("http://example.com/missing")
        self.assertEqual(len(self.server.hits), 1)

    def test_private_redirect_is_denied_before_second_contact(self):
        with self.assertRaisesRegex(Denied, "non_public_dns_answer"):
            self.reader.get("http://example.com/redirect-private")
        self.assertEqual(self.resolutions, ["example.com", "private.example.com"])
        self.assertEqual(len(self.connections), 1)
        self.assertEqual(len(self.server.hits), 1)

    def test_redirect_is_refused_for_an_exact_skill_grant_read(self):
        reader = PinnedReader(resolver=self.resolve, connect=self.reader.connect, redirects=False)
        with self.assertRaisesRegex(Denied, "redirect_refused"):
            reader.get("http://example.com/redirect-public")
        self.assertEqual(self.resolutions, ["example.com"])
        self.assertEqual(len(self.server.hits), 1)

    def test_public_redirect_revalidates_dns_each_hop(self):
        self.assertEqual(self.reader.get("http://example.com/redirect-public").url, "http://next.example.com/ok")
        self.assertEqual(self.resolutions, ["example.com", "next.example.com"])
        self.assertEqual(self.server.hits[-1], ("/ok", "next.example.com"))

    def test_dns_rebinding_cannot_re_resolve_between_check_and_connect(self):
        calls = []
        def resolver(host, port, **kwargs):
            calls.append(host)
            ip = "93.184.216.34" if len(calls) == 1 else "127.0.0.1"
            return [(socket.AF_INET, socket.SOCK_STREAM, 6, "", (ip, port))]
        self.reader.resolver = resolver
        self.reader.get("http://example.com/ok")
        self.assertEqual(len(calls), 1)

    def test_environment_proxy_is_ignored(self):
        names = ("HTTP_PROXY", "HTTPS_PROXY", "ALL_PROXY", "http_proxy", "https_proxy", "all_proxy")
        old = {key: os.environ.get(key) for key in names}
        try:
            for key in names:
                os.environ[key] = "http://127.0.0.1:1"
            self.assertEqual(self.reader.get("http://example.com/ok").body, b"synthetic public response")
        finally:
            for key, value in old.items():
                if value is None:
                    os.environ.pop(key, None)
                else:
                    os.environ[key] = value


# A web search reads Bing News, Wikipedia and Bing web (runtime/egress/search.py).
SEARCH_READS = 3


class BrokerTests(unittest.TestCase):
    @contextmanager
    def http_owner(self):
        server = Server(("127.0.0.1", 0), self.broker)
        thread = threading.Thread(target=lambda: server.serve_forever(poll_interval=0.01), daemon=True)
        thread.start()
        try:
            yield server.server_address
        finally:
            server.shutdown()
            server.server_close()
            thread.join()

    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        owner = self
        class Reader:
            def get(_, url, control=None):
                owner.hits.append(url)
                body = b'<rss><channel><item><link>https://example.com/page</link><title>Public page</title><description>Synthetic result</description></item></channel></rss>' if "/search?" in url else b"synthetic public page"
                return Document(url, "text/plain", body)
        self.hits = []
        self.broker = Broker(ReleasePolicy(ISSUERS), self.temp.name, Reader())

    def tearDown(self):
        self.broker.close()
        self.temp.cleanup()

    def research_start(self):
        issuer = replace(ISSUERS["test-client-device"], operations=frozenset({"public.fetch", "public.search", "public.research"}))
        self.broker.policy = ReleasePolicy({"test-client-device": issuer})
        operation = {"kind": "public.research", "seed": "synthetic public seed", "searchKind": "web"}
        proof = permit(operation)
        result = self.broker.execute({"authorization": proof, "operation": operation})
        self.assertEqual(self.hits, [])
        self.assertEqual(result["seed"], operation["seed"])
        return proof, result["researchAuthorization"], issuer

    def test_site_icon_requires_observed_page_and_research_authority(self):
        proof, authority, _ = self.research_start()
        page = "https://example.com/article"
        fetch = {"kind": "public.fetch", "url": page}
        icon = {"kind": "public.site_icon", "url": page}
        png = base64.b64decode(
            "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAIAAACQd1PeAAAADElEQVR4nGOQCFoGAAGWARH7InMeAAAAAElFTkSuQmCC")
        owner = self
        class PageReader:
            def get(self, url, control=None):
                owner.hits.append(url)
                body = (b'<head><meta property="og:site_name" content="Example News">'
                        b'<link rel="icon" href="https://other.example.net/icon.png">'
                        b'<link rel="icon" href="/assets/news.png"></head>')
                return Document(url, "text/html", body)
        class IconReader:
            def get(self, url, control=None, redirects=True):
                owner.hits.append(url)
                if redirects:
                    raise AssertionError("Icon reader permits redirects")
                return Document(url, "image/png", png)
            def close(self):
                pass
        self.broker.reader = PageReader()
        self.broker.icon_reader.close()
        self.broker.icon_reader = IconReader()
        for auth in (authority, permit(fetch)):
            with self.assertRaises(Denied):
                self.broker.execute({"authorization": auth, "operation": icon})
        self.assertEqual(self.hits, [])
        direct = self.broker.execute({"authorization": permit(fetch), "operation": fetch})
        self.assertEqual(direct["site"], {"siteName": "Example News"})
        self.assertEqual(self.hits, [page])
        result = self.broker.execute({"authorization": authority, "operation": fetch})
        self.assertEqual(result["site"], {"siteName": "Example News", "iconLookupAvailable": True})
        with self.assertRaises(Denied):
            self.broker.execute({"authorization": authority, "operation": dict(icon, url=page + "/other")})
        restored = self.broker.execute({"authorization": authority, "operation": icon})
        self.assertTrue(restored["iconDataUrl"].startswith("data:image/png;base64,"))
        self.assertEqual(self.hits, [page, page, "https://example.com/assets/news.png"])
        with self.assertRaises(Denied):
            self.broker.execute({"authorization": authority, "operation": icon})
        cached = self.broker.execute({"authorization": authority, "operation": fetch})
        self.assertEqual(cached["site"], restored)
        self.assertEqual(self.hits[-1], page)
        self.broker.revoke(proof)
        with self.assertRaises(Denied):
            self.broker.execute({"authorization": authority, "operation": icon})

    def test_public_research_exact_seed_supports_public_model_followups(self):
        proof, authority, _ = self.research_start()
        query = {"kind": "public.search", "query": "related public question", "searchKind": "web", "limit": 5}
        result = self.broker.execute({"authorization": authority, "operation": query})
        self.assertEqual(result["results"][0]["url"], "https://example.com/page")
        self.broker.execute({"authorization": authority, "operation": {"kind": "public.fetch", "url": "https://example.com/page"}})
        self.assertEqual(len(self.hits), SEARCH_READS + 1)
        repeated = self.broker.execute({"authorization": proof, "operation": proof["meshApproval"]["payload"]["approval"]["egressRelease"]["operations"][0]})
        self.assertEqual(repeated["researchAuthorization"], authority)
        self.assertEqual(len(self.hits), SEARCH_READS + 1)

    def test_research_lost_reply_and_restart_retain_one_context_and_expiry(self):
        proof, authority, issuer = self.research_start()
        expiry = self.broker.db.execute("SELECT expires FROM research").fetchone()[0]
        reader = self.broker.reader
        self.broker.close()
        self.broker = Broker(ReleasePolicy({"test-client-device": issuer}), self.temp.name, reader)
        operation = proof["meshApproval"]["payload"]["approval"]["egressRelease"]["operations"][0]
        returned = []
        failures = []
        def repeat():
            try:
                returned.append(self.broker.execute({"authorization": proof, "operation": operation}))
            except Exception as error:
                failures.append(type(error).__name__)
        threads = [threading.Thread(target=repeat) for _ in range(6)]
        for thread in threads:
            thread.start()
        for thread in threads:
            thread.join()
        self.assertEqual(failures, [])
        self.assertEqual(len(returned), 6)
        self.assertTrue(all(row["researchAuthorization"] == authority for row in returned))
        self.assertEqual(self.broker.db.execute("SELECT count(*),max(expires) FROM research").fetchone(), (1, expiry))
        self.assertEqual(self.hits, [])

    def test_existing_research_reopens_after_initial_window_without_new_authority(self):
        proof, authority, _ = self.research_start()
        operation = proof["meshApproval"]["payload"]["approval"]["egressRelease"]["operations"][0]
        initial_time = proof["meshApproval"]["createdAtEpochMs"] / 1000
        self.broker.policy.clock = lambda: initial_time + 130
        result = self.broker.execute({"authorization": proof, "operation": operation})
        self.assertEqual(result["researchAuthorization"], authority)
        old_proof = permit(operation, createdAtEpochMs=int((time.time() - 130) * 1000))
        with self.assertRaisesRegex(Denied, "expired_release"):
            self.broker.execute({"authorization": old_proof, "operation": operation})
        self.assertEqual(self.broker.db.execute("SELECT count(*) FROM research").fetchone()[0], 1)
        self.assertEqual(self.hits, [])

    def test_research_storage_failure_rolls_back_the_consumed_permission(self):
        issuer = replace(ISSUERS["test-client-device"], operations=frozenset({"public.fetch", "public.search", "public.research"}))
        self.broker.policy = ReleasePolicy({"test-client-device": issuer})
        operation = {"kind": "public.research", "seed": "new exact public seed", "searchKind": "web"}
        proof = permit(operation)
        self.broker.db.execute("CREATE TRIGGER fail_research BEFORE INSERT ON research BEGIN SELECT RAISE(ABORT,'fixture storage failure'); END")
        self.broker.db.commit()
        with self.assertRaises(sqlite3.IntegrityError):
            self.broker.execute({"authorization": proof, "operation": operation})
        self.assertEqual(self.broker.db.execute("SELECT count(*) FROM used").fetchone()[0], 0)
        self.assertEqual(self.broker.db.execute("SELECT count(*) FROM research").fetchone()[0], 0)
        self.broker.db.execute("DROP TRIGGER fail_research")
        self.broker.db.commit()
        result = self.broker.execute({"authorization": proof, "operation": operation})
        self.assertIn("researchAuthorization", result)
        self.assertEqual(self.hits, [])

    def test_public_research_has_no_append_files_generic_or_model_authority_route(self):
        _, authority, _ = self.research_start()
        for operation in ({"kind": "public.research", "seed": "private-canary", "searchKind": "web"},
                          {"kind": "public.search", "query": "public", "searchKind": "web", "limit": 5, "body": "private-canary"},
                          {"kind": "external.post", "url": "https://example.com/"},
                          {"kind": "public.fetch", "url": "http://127.0.0.1/"}):
            with self.subTest(operation=operation), self.assertRaises(Denied):
                self.broker.execute({"authorization": authority, "operation": operation})
        with self.assertRaises(Denied):
            self.broker.execute({"authorization": {"research": "0" * 64}, "operation": {"kind": "public.fetch", "url": "https://example.com/"}})
        self.assertEqual(self.hits, [])

    def test_public_research_rotation_operation_revocation_stop_and_expiry(self):
        proof, authority, issuer = self.research_start()
        operation = {"kind": "public.fetch", "url": "https://example.com/page"}
        for changed in (replace(issuer, revoked=True), replace(issuer, principal="foreign-owner"),
                        replace(issuer, operations=frozenset({"public.research", "public.search"})),
                        replace(issuer, public_key=issuer.public_key + b"\n")):
            self.broker.policy = ReleasePolicy({"test-client-device": changed})
            with self.assertRaises(Denied):
                self.broker.execute({"authorization": authority, "operation": operation})
        self.broker.policy = ReleasePolicy({"test-client-device": issuer})
        self.broker.execute({"authorization": proof, "operation": {"kind": "public.revoke"}})
        with self.assertRaisesRegex(Denied, "release_cancelled"):
            self.broker.execute({"authorization": authority, "operation": operation})
        self.broker.db.execute("UPDATE research SET expires=0")
        self.broker.db.commit()
        with self.assertRaisesRegex(Denied, "invalid_public_research"):
            self.broker.execute({"authorization": authority, "operation": operation})
        self.assertEqual(self.hits, [])

    def test_search_releases_only_exact_query_to_fixed_adapter(self):
        operation = {"kind": "public.search", "query": "synthetic public query", "searchKind": "web", "limit": 5}
        result = self.broker.execute({"authorization": permit(operation), "operation": operation})
        self.assertEqual(result["results"][0]["url"], "https://example.com/page")
        self.assertCountEqual(self.hits, [
            "https://www.bing.com/news/search?q=synthetic+public+query&format=rss&setmkt=en-US&setlang=en&cc=US",
            "https://en.wikipedia.org/w/api.php?action=query&list=search&srsearch=synthetic+public+query&srlimit=10"
            "&srprop=snippet&format=json&formatversion=2&utf8=1",
            "https://www.bing.com/search?format=rss&q=synthetic+public+query"])
        permission = result["results"][0]["readAuthorization"]
        self.broker.execute({"authorization": permission, "operation": {"kind": "public.fetch", "url": "https://example.com/page"}})
        self.assertEqual(len(self.hits), SEARCH_READS + 1)
        with self.assertRaisesRegex(Denied, "invalid_public_reference"):
            self.broker.execute({"authorization": permission, "operation": {"kind": "public.fetch", "url": "https://example.com/page?secret=canary"}})
        self.assertEqual(len(self.hits), SEARCH_READS + 1)

    def test_reference_is_revoked_when_device_enrollment_is_revoked(self):
        operation = {"kind": "public.search", "query": "public query", "searchKind": "web", "limit": 5}
        result = self.broker.execute({"authorization": permit(operation), "operation": operation})
        reference = result["results"][0]["readAuthorization"]
        self.broker.policy = ReleasePolicy({"test-client-device": replace(ISSUERS["test-client-device"], revoked=True)})
        with self.assertRaisesRegex(Denied, "unknown_issuer"):
            self.broker.execute({"authorization": reference, "operation": {"kind": "public.fetch", "url": "https://example.com/page"}})
        self.assertEqual(len(self.hits), SEARCH_READS)

    def test_reference_key_rotation_permission_change_and_expiry_revoke_access(self):
        operation = {"kind": "public.search", "query": "public query", "searchKind": "web", "limit": 5}
        result = self.broker.execute({"authorization": permit(operation), "operation": operation})
        reference = result["results"][0]["readAuthorization"]
        fetch = {"kind": "public.fetch", "url": "https://example.com/page"}
        other_key = rsa.generate_private_key(public_exponent=65537, key_size=2048).public_key().public_bytes(
            serialization.Encoding.PEM, serialization.PublicFormat.SubjectPublicKeyInfo)
        for changed in (replace(ISSUERS["test-client-device"], public_key=other_key),
                        replace(ISSUERS["test-client-device"], operations=frozenset({"public.search"}))):
            self.broker.policy = ReleasePolicy({"test-client-device": changed})
            with self.assertRaisesRegex(Denied, "invalid_authority"):
                self.broker.execute({"authorization": reference, "operation": fetch})
        self.broker.policy = ReleasePolicy(ISSUERS)
        self.broker.db.execute("UPDATE refs SET expires=0")
        with self.assertRaisesRegex(Denied, "invalid_public_reference"):
            self.broker.execute({"authorization": reference, "operation": fetch})
        self.assertEqual(len(self.hits), SEARCH_READS)

    def test_cancelled_release_blocks_reference_and_unused_operations_but_allows_new_consent(self):
        search = {"kind": "public.search", "query": "public query", "searchKind": "web", "limit": 5}
        fetch = {"kind": "public.fetch", "url": "https://example.com/page"}
        authorization = permit(search, operations=[search, fetch])
        result = self.broker.execute({"authorization": authorization, "operation": search})
        reference = result["results"][0]["readAuthorization"]
        self.assertTrue(self.broker.execute({"authorization": reference, "operation": {"kind": "public.revoke"}})["revoked"])
        for permission in (reference, authorization):
            with self.assertRaisesRegex(Denied, "release_cancelled"):
                self.broker.execute({"authorization": permission, "operation": fetch})
        self.assertEqual(len(self.hits), SEARCH_READS)
        self.broker.execute({"authorization": permit(fetch), "operation": fetch})
        self.assertEqual(len(self.hits), SEARCH_READS + 1)

    def test_exact_batch_revokes_multiple_clock_skewed_releases_and_allows_fresh_consent(self):
        search = {"kind": "public.search", "query": "public query", "searchKind": "web", "limit": 5}
        fetch = {"kind": "public.fetch", "url": "https://example.com/page"}
        old = [permit(search, operations=[search, fetch], createdAtEpochMs=int((time.time() + skew) * 1000))
               for skew in (-4, 4)]
        references = [self.broker.execute({"authorization": permission, "operation": search})["results"][0]["readAuthorization"]
                      for permission in old]
        result = self.broker.execute({"authorization": {"releases": old}, "operation": {"kind": "public.revoke"}})
        self.assertEqual(result, {"revoked": True, "count": 2})
        for permission in old + references:
            with self.assertRaisesRegex(Denied, "release_cancelled"):
                self.broker.execute({"authorization": permission, "operation": fetch})
        self.broker.execute({"authorization": permit(fetch), "operation": fetch})
        self.assertEqual(len(self.hits), 2 * SEARCH_READS + 1)
        for bad in ({"releases": []}, {"releases": [{"task": "synthetic-task"}]}, {"releases": [{"releases": old}]}):
            with self.assertRaisesRegex(Denied, "invalid_revocation_batch"):
                self.broker.execute({"authorization": bad, "operation": {"kind": "public.revoke"}})

    def test_stop_during_dns_kills_reader_before_ack_and_no_late_network_occurs(self):
        self.stop_during_dns(warm=0)

    def test_stop_during_dns_kills_a_warm_reader_and_no_late_network_occurs(self):
        self.stop_during_dns(warm=1)

    def stop_during_dns(self, warm):
        from concurrent.futures import ThreadPoolExecutor
        fetch = {"kind": "public.fetch", "url": "https://example.com/page"}
        permission = permit(fetch)
        marker = Path(self.temp.name) / "lookup-started"
        late = Path(self.temp.name) / "late-network"
        worker = Path(self.temp.name) / "synthetic-reader.py"
        # The canary does no external I/O. Its late marker stands for the first
        # attempted connect after a blocked resolver returns.
        worker.write_text("import os,time\nfrom pathlib import Path\ngate=int(os.environ['NAIM_READER_GATE_FD'])\nassert os.read(gate,1)==b'1'\nos.close(gate)\n"
                          + "Path(" + repr(str(marker)) + ").write_text(str(os.getpid()))\ntime.sleep(2)\nPath(" + repr(str(late)) + ").write_text('synthetic network attempt')\n")
        self.broker.reader = PublicReader(timeout=5, warm=warm, _worker_command=[sys.executable, "-I", str(worker)])
        self.addCleanup(self.broker.reader.close)
        self.broker.reader.prestart()
        self.assertEqual(self.broker.reader.idle(), warm)
        with ThreadPoolExecutor(max_workers=1) as pool:
            future = pool.submit(self.broker.execute, {"authorization": permission, "operation": fetch})
            deadline = time.monotonic() + 2
            while not marker.exists() and time.monotonic() < deadline:
                time.sleep(.01)
            self.assertTrue(marker.exists())
            pid = int(marker.read_text())
            self.assertTrue(self.broker.execute({"authorization": permission, "operation": {"kind": "public.revoke"}})["revoked"])
            with self.assertRaises(ProcessLookupError):
                os.kill(pid, 0)
            with self.assertRaisesRegex(Denied, "release_cancelled"):
                future.result(timeout=1)
        self.assertFalse(late.exists())
        self.assertEqual(self.hits, [])

    def test_original_signed_approval_can_cancel_all_unused_operations(self):
        fetch = {"kind": "public.fetch", "url": "https://example.com/page"}
        authorization = permit(fetch)
        self.assertTrue(self.broker.execute({"authorization": authorization, "operation": {"kind": "public.revoke"}})["revoked"])
        with self.assertRaisesRegex(Denied, "release_cancelled"):
            self.broker.execute({"authorization": authorization, "operation": fetch})
        self.assertEqual(self.hits, [])

    def test_replay_is_denied_before_network(self):
        operation = {"kind": "public.fetch", "url": "https://example.com/page"}
        payload = {"authorization": permit(operation), "operation": operation}
        self.broker.execute(payload)
        with self.assertRaisesRegex(Denied, "release_replayed"):
            self.broker.execute(payload)
        self.assertEqual(len(self.hits), 1)

    def test_denied_request_has_no_network_or_private_audit_payload(self):
        canary = "synthetic-private-canary-do-not-log"
        operation = {"kind": "public.fetch", "url": "https://example.com/page", "file": canary}
        with self.assertRaises(Denied):
            self.broker.execute({"authorization": permit(operation), "operation": operation})
        self.assertEqual(self.hits, [])
        data = (Path(self.temp.name) / "audit.jsonl").read_text()
        for value in (canary, "test-owner", "synthetic-task", "example.com", "signature", "explicit-public-release"):
            self.assertNotIn(value, data)

    def test_http_server_does_not_offer_proxy_or_connect(self):
        server = Server(("127.0.0.1", 0), self.broker)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        try:
            for method, path in (("CONNECT", "example.com:443"), ("GET", "http://example.com/?secret=canary")):
                connection = http.client.HTTPConnection(*server.server_address)
                connection.request(method, path)
                self.assertEqual(connection.getresponse().status, 405)
                connection.close()
            self.assertEqual(self.hits, [])
        finally:
            server.shutdown()
            server.server_close()
            thread.join()

    def test_http_signed_read_keeps_scope_and_rejects_replay_before_network(self):
        operation = {"kind": "public.fetch", "url": "https://example.com/page"}
        payload = {"authorization": permit(operation), "operation": operation}
        with self.http_owner() as address:
            def post(value):
                connection = http.client.HTTPConnection(*address, timeout=2)
                try:
                    connection.request("POST", "/v1/execute", body=canonical(value),
                                       headers={"Content-Type": "application/json"})
                    response = connection.getresponse()
                    return response.status, json.loads(response.read())
                finally:
                    connection.close()
            status, result = post(payload)
            self.assertEqual(status, 200)
            self.assertEqual(base64.b64decode(result["bodyBase64"]), b"synthetic public page")
            self.assertEqual(post(payload), (403, {"error": "release_replayed"}))
            foreign = {"authorization": permit(operation, principal="foreign-owner"), "operation": operation}
            self.assertEqual(post(foreign), (403, {"error": "invalid_authority"}))
            private = {"kind": "public.fetch", "url": "http://127.0.0.1/private-canary"}
            self.assertEqual(post({"authorization": permit(private), "operation": private})[0], 403)
        self.assertEqual(self.hits, [operation["url"]])

    def test_http_ambiguous_frames_and_invalid_json_never_enter_the_reader(self):
        frames = [
            (b"Content-Length: +1\r\n", b"0"),
            (b"Content-Length: 1_0\r\n", b"0" * 10),
            (b"Content-Length: 1\r\nContent-Length: 1\r\n", b"0"),
            (b"Content-Length: 1\r\nTransfer-Encoding: chunked\r\n", b"0"),
            (b"Content-Length: 2097153\r\n", b""),
            (b"Content-Length: 1\r\n", b"{"),
        ]
        for body in (b'{"operation":{},"operation":{}}', b'{"operation":NaN}', b'{"operation":Infinity}'):
            frames.append((b"Content-Length: " + str(len(body)).encode() + b"\r\n", body))
        with self.http_owner() as address:
            for header, body in frames:
                with self.subTest(header=header), socket.create_connection(address, timeout=2) as stream:
                    stream.sendall(b"POST /v1/execute HTTP/1.1\r\nHost: local.fixture\r\n" + header + b"\r\n" + body)
                    response = http.client.HTTPResponse(stream)
                    response.begin()
                    self.assertEqual(response.status, 400)
                    response.read()
        self.assertEqual(self.hits, [])

    def test_malformed_registry_fails_closed_for_an_existing_reference(self):
        path = Path(self.temp.name) / "issuers.json"
        row = {"publicKeyPem": PUBLIC.decode(), "principal": "test-owner", "plane": "test-plane",
               "operations": ["public.fetch", "public.search"], "targetDeviceId": "head-device-not-authorized-to-sign",
               "role": "surface", "revoked": False}
        path.write_text(json.dumps({"test-client-device": row}))
        self.broker.policy = ReleasePolicy({}, issuer_loader=lambda: load_issuers(str(path)))
        operation = {"kind": "public.search", "query": "public canary", "searchKind": "web", "limit": 5}
        found = self.broker.execute({"authorization": permit(operation), "operation": operation})
        reference = found["results"][0]["readAuthorization"]
        fetch = {"authorization": reference, "operation": {"kind": "public.fetch", "url": "https://example.com/page"}}
        for patch in ({"revoked": "true"}, {"revoked": "false"}, {"operations": "public.fetch"},
                      {"principal": ""}, {"role": "model"}, {"privateKeyPem": "not accepted"}):
            with self.subTest(patch=patch):
                path.write_text(json.dumps({"test-client-device": dict(row, **patch)}))
                with self.assertRaisesRegex(Denied, "issuer_registry_unavailable"):
                    self.broker.execute(fetch)
        path.write_text(json.dumps({"test-client-device": dict(row, revoked=True)}))
        with self.assertRaisesRegex(Denied, "unknown_issuer"):
            self.broker.execute(fetch)
        self.assertEqual(len(self.hits), SEARCH_READS)


if __name__ == "__main__":
    unittest.main()

"""Synthetic real-HTTP controls for the fixed internal serving boundary."""
import asyncio
import contextlib
import copy
import io
import importlib.util
import json
import os
from pathlib import Path
import re
import unittest
from unittest.mock import patch

import aiohttp
from aiohttp import web
from aiohttp.test_utils import TestServer

from policy import Denied, Policy, PROVIDED_FIELDS
from server import create_app

HEAD = "synthetic-serving-credential-0123456789"
CONTROL = "naim_sa_synthetic_controller_plane_012345"
OBSERVE = "naim_sa_synthetic_read_only_0123456789"
PRIVATE = "synthetic-private-serving-context-canary"
PREFIX = "/api/v1/planes/synthetic"


class ServingTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.captures = []
        self.mode = "valid"
        self.authority_mode = "valid"
        self.authority_target = "plane"
        self.authority_calls = 0
        self.started = asyncio.Event()
        self.cancelled = asyncio.Event()
        self.audit = io.StringIO()
        self.audit_scope = contextlib.redirect_stdout(self.audit)
        self.audit_scope.__enter__()

        async def controller(request):
            body = await request.read()
            if request.path == "/api/v1/auth/service-account/status":
                self.authority_calls += 1
                if request.headers.get("Authorization") not in ("Bearer " + CONTROL, "Bearer " + OBSERVE):
                    return web.json_response({"status": "unauthorized"}, status=401)
                plane = request.headers.get("Authorization") == "Bearer " + CONTROL
                change = self.authority_target == ("plane" if plane else "observe")
                account = {"id": "synthetic-plane" if plane else "synthetic-observe",
                           "plane_name": "synthetic" if plane else "",
                           "scopes": ["plane:access", "subject:access", "knowledge:read", "knowledge:write", "knowledge:delete"] if plane else ["controller:read"],
                           "expires_at": "2099-01-01T00:00:00Z"}
                if change and self.authority_mode == "inactive":
                    return web.json_response({"status": "unauthorized"}, status=401)
                if change and self.authority_mode == "wrong_plane":
                    account["plane_name"] = "foreign"
                if change and self.authority_mode == "insufficient":
                    account["scopes"] = []
                if change and self.authority_mode == "broader":
                    account["scopes"].append("model-library:write")
                if change and self.authority_mode == "expired":
                    account["expires_at"] = "2000-01-01T00:00:00Z"
                return web.json_response({"service_account": account})
            self.captures.append((request.raw_path, dict(request.headers), body))
            self.started.set()
            if self.mode == "blocked_headers":
                try:
                    await asyncio.sleep(30)
                except asyncio.CancelledError:
                    self.cancelled.set()
                    raise
            if self.mode == "redirect":
                return web.Response(status=302, headers={"Location": "https://unrelated.invalid/" + PRIVATE})
            if self.mode == "error":
                return web.Response(status=429, headers={"Retry-After": "7"}, text="busy")
            if self.mode == "empty_success":
                return web.Response(status=204)
            headers = [("x-naim-context-mode", "provided_only")]
            if self.mode == "missing":
                headers = []
            if self.mode == "wrong":
                headers = [("x-naim-context-mode", "provided_only-extra")]
            if self.mode == "duplicate":
                headers *= 2
            stream = bool(body and json.loads(body).get("stream"))
            if stream:
                response = web.StreamResponse(headers=headers + [("Content-Type", "text/event-stream")])
                await response.prepare(request)
                if self.mode == "blocked_body":
                    try:
                        await asyncio.sleep(30)
                    except asyncio.CancelledError:
                        self.cancelled.set()
                        raise
                await response.write(b"data: public\n\ndata: [DONE]\n\n")
                return response
            return web.Response(body=b'{"answer":"public"}', headers=headers,
                                content_type="application/json")

        upstream = web.Application()
        upstream.router.add_route("*", "/{tail:.*}", controller)
        self.upstream = TestServer(upstream, handler_cancellation=True)
        await self.upstream.start_server()
        self.config = {"controller": str(self.upstream.make_url("/")).rstrip("/"),
                       "plane": "synthetic", "accepted_models": ["admitted-model"],
                       "max_request_bytes": 64 * 1024 * 1024,
                       "max_response_bytes": 64 * 1024 * 1024,
                       "max_connections": 16, "max_duration_seconds": 5}
        self.policy = Policy(self.config)
        self.environment = patch.dict(os.environ, {"HTTP_PROXY": "http://127.0.0.1:1/" + PRIVATE,
                                                   "ALL_PROXY": "http://127.0.0.1:1/" + PRIVATE,
                                                   "NETRC": PRIVATE})
        self.environment.start()
        self.gateway = TestServer(create_app(self.policy, HEAD, CONTROL, OBSERVE), handler_cancellation=True)
        await self.gateway.start_server()
        self.client = aiohttp.ClientSession(trust_env=False)

    async def asyncTearDown(self):
        await self.client.close()
        await self.gateway.close()
        await self.upstream.close()
        self.environment.stop()
        self.audit_scope.__exit__(None, None, None)
        self.assertNotIn(PRIVATE, self.audit.getvalue())
        self.assertNotIn(HEAD, self.audit.getvalue())
        self.assertNotIn(CONTROL, self.audit.getvalue())
        self.assertNotIn(OBSERVE, self.audit.getvalue())

    async def test_subject_knowledge_sync_retains_body_and_strips_private_headers(self):
        headers = {"Authorization": "Bearer " + HEAD, "x-naim-subject-id": "alice",
                   "x-naim-knowledge-service-token": PRIVATE,
                   "x-naim-knowledge-client-sync-access": PRIVATE}
        for suffix, data in (("export", {"include_blocks": True, "include_relations": True, "limit": 1}),
                             ("push", {"writes": [{"outbox_id": "one", "entity_type": "kv_block",
                                 "entity_id": "block", "operation": "upsert", "base_hash": "",
                                 "payload": {"principal_id": "untrusted", "body": PRIVATE}}]})):
            async with self.client.post(self.gateway.make_url(PREFIX + "/knowledge-vault/client-sync/" + suffix),
                                        json=data, headers=headers) as response:
                self.assertEqual(response.status, 200)
                await response.read()
            _, captured, body = self.captures[-1]
            self.assertEqual(json.loads(body), data)
            lowered = {name.lower(): value for name, value in captured.items()}
            self.assertEqual(lowered["x-naim-subject-id"], "alice")
            self.assertNotIn("x-naim-knowledge-service-token", lowered)
            self.assertNotIn("x-naim-knowledge-client-sync-access", lowered)

    async def test_public_read_and_revocation_use_fixed_controller_and_separate_authority(self):
        authority = {"meshApproval": {"signature": PRIVATE, "payload": {"native": "fixture"}}}
        cases = (("research", {"seed": "  Slovenské <signs> 🙂  ", "searchKind": "images", "egress_authorization": authority}),
                 ("search", {"query": "  Slovenské <signs> 🙂  ", "kind": "images", "limit": 12,
                             "egress_authorization": {"research": PRIVATE}}),
                 ("fetch", {"url": "https://example.org/signs?text=exact&edition=2026",
                            "egress_authorization": {"reference": PRIVATE}}),
                 ("revoke", {"egress_authorization": {"releases": [authority, {"reference": PRIVATE}]}}))
        headers = {"Authorization": "Bearer " + HEAD, "x-naim-subject-id": "owner", "Cookie": PRIVATE,
                   "x-naim-session-token": PRIVATE}
        for operation, data in cases:
            path = PREFIX + "/webgateway/" + operation
            async with self.client.post(self.gateway.make_url(path), json=data, headers=headers) as response:
                self.assertEqual(response.status, 200)
                self.assertNotIn("x-naim-context-mode", response.headers)
                await response.read()
            actual_path, actual_headers, actual_body = self.captures[-1]
            self.assertEqual(actual_path, path)
            self.assertEqual(json.loads(actual_body), data)
            self.assertEqual(actual_headers["Authorization"], "Bearer " + CONTROL)
            self.assertEqual(actual_headers["x-naim-session-token"], CONTROL)
            self.assertEqual(actual_headers["x-naim-subject-id"], "owner")
            self.assertNotIn("Cookie", actual_headers)
        async with self.client.get(self.gateway.make_url(PREFIX + "/webgateway/status"), headers=headers) as response:
            self.assertEqual(response.status, 200)
            await response.read()
        self.assertEqual(len(self.captures), 5)

    async def test_public_route_cannot_be_a_proxy_or_implicit_router(self):
        body = {"query": "public signs", "egress_authorization": {"research": PRIVATE}}
        headers = {"Authorization": "Bearer " + HEAD, "x-naim-subject-id": "owner"}
        cases = [("search", {"query": "public signs"}),
                 ("search", {**body, "headers": {"Cookie": PRIVATE}}),
                 ("search", {**body, "limit": True}), ("search", {**body, "limit": 21}),
                 ("search", {**body, "private_context": PRIVATE}),
                 ("research", {"seed": "public signs", "egress_authorization": {"meshApproval": {}}}),
                 ("fetch", {"url": "https://example.org", "egress_authorization": {}, "body": PRIVATE}),
                 ("fetch", {"url": "https://example.org", "egress_authorization": {"reference": PRIVATE}, "rendered": "true"}),
                 ("revoke", {"egress_authorization": {"reference": PRIVATE}, "target": PRIVATE}),
                 ("resolve", body), ("sessions", body), ("search?plane=foreign", body)]
        for suffix, data in cases:
            async with self.client.post(self.gateway.make_url(PREFIX + "/webgateway/" + suffix),
                                        json=data, headers=headers) as response:
                self.assertEqual(response.status, 403)
                await response.read()
        for method, path, data, subject in (
                ("GET", PREFIX + "/webgateway/search", None, True),
                ("POST", "/api/v1/planes/foreign/webgateway/search", body, True),
                ("POST", PREFIX + "/webgateway/search", body, False),
                ("GET", PREFIX + "/webgateway/status", None, False),
                ("CONNECT", PREFIX + "/webgateway/fetch", None, True)):
            actual_headers = headers if subject else {"Authorization": "Bearer " + HEAD}
            async with self.client.request(method, self.gateway.make_url(path), json=data,
                                           headers=actual_headers) as response:
                self.assertGreaterEqual(response.status, 400)
                await response.read()
        self.assertEqual(self.captures, [])

    async def test_subject_knowledge_sync_rejects_selectors_and_missing_subject(self):
        root = PREFIX + "/knowledge-vault/client-sync/"
        for suffix, data, subject in (("export", {"scope_ids": ["foreign"]}, "alice"),
                                     ("export?service_id=foreign", {}, "alice"),
                                     ("export", {}, None),
                                     ("push", {"writes": [], "owner_scope": "foreign"}, "alice"),
                                     ("push", {"writes": [{"entity_type": "admin"}]}, "alice")):
            headers = {"Authorization": "Bearer " + HEAD}
            if subject:
                headers["x-naim-subject-id"] = subject
            async with self.client.post(self.gateway.make_url(root + suffix), json=data, headers=headers) as response:
                self.assertEqual(response.status, 403)
                await response.read()
        self.assertEqual(self.captures, [])

    def payload(self):
        return {"context_mode": "provided_only", "store": False, "auto_skills": False,
                "web_lookup_disabled": True,
                "messages": [{"role": "user", "content": PRIVATE + " Příliš 日本語 🧭 \u0000"}],
                "model": "admitted-model", "temperature": .17, "max_tokens": 731,
                "chat_template_kwargs": {"enable_thinking": False},
                "response_format": {"type": "json_object"}, "stream": False,
                "stream_options": {"include_usage": True}, "include_reasoning": True}

    async def send(self, body=None, path=PREFIX + "/interaction/chat/completions", **kwargs):
        headers = kwargs.pop("headers", {"Authorization": "Bearer " + HEAD})
        return await self.client.post(self.gateway.make_url(path), json=self.payload() if body is None else body,
                                      headers=headers, **kwargs)

    async def test_exact_messages_settings_and_credential_separation(self):
        payload = self.payload()
        async with await self.send(payload, headers={"Authorization": "Bearer " + HEAD,
                                                     "Cookie": PRIVATE, "x-naim-subject-id": "owner"}) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(response.headers.getall("x-naim-context-mode"), ["provided_only"])
            self.assertEqual(await response.json(), {"answer": "public"})
        path, headers, body = self.captures[0]
        self.assertEqual(path, PREFIX + "/interaction/chat/completions")
        self.assertEqual(json.loads(body), payload)
        self.assertEqual(headers["Authorization"], "Bearer " + CONTROL)
        self.assertEqual(headers["x-naim-subject-id"], "owner")
        self.assertNotIn("Cookie", headers)
        self.assertNotIn(HEAD, str(headers))
        self.assertEqual(self.authority_calls, 2, "Requests must not add another startup check")

    async def test_preparation_preserves_context_authority_and_cannot_stream(self):
        payload = self.payload()
        payload.pop("stream_options")
        path = PREFIX + "/interaction/chat/completions/prepare"
        async with await self.send(payload, path=path,
                                   headers={"Authorization": "Bearer " + HEAD,
                                            "x-naim-subject-id": "owner"}) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(response.headers.getall("x-naim-context-mode"), ["provided_only"])
            await response.read()
        actual_path, headers, body = self.captures[0]
        self.assertEqual(actual_path, path)
        self.assertEqual(json.loads(body), payload)
        self.assertEqual(headers["Authorization"], "Bearer " + CONTROL)
        self.assertEqual(headers["x-naim-subject-id"], "owner")
        for change in ({"stream": True}, {"stream_options": {"include_usage": True}},
                       {"context_mode": "automatic"}):
            async with await self.send({**payload, **change}, path=path) as response:
                self.assertEqual(response.status, 403)
                await response.read()
        self.assertEqual(len(self.captures), 1)

    async def test_unknown_path_method_plane_query_and_admin_are_preconnect_denied(self):
        for path in ("/api/v1/model-library/download", "/api/v1/auth/ssh/challenge",
                     "/api/v1/planes/foreign/interaction/chat/completions",
                     PREFIX + "/interaction/chat/completions?target=https://unrelated.invalid/",
                     PREFIX + "/../model-library/download", PREFIX + "/%2e%2e/download"):
            async with await self.send(path=path) as response:
                self.assertEqual(response.status, 403)
        async with self.client.request("CONNECT", self.gateway.make_url(PREFIX),
                                       headers={"Authorization": "Bearer " + HEAD}) as response:
            self.assertGreaterEqual(response.status, 400)
        self.assertEqual(self.captures, [])

    async def test_unknown_body_model_flags_and_messages_are_preconnect_denied(self):
        mutations = [("source_url", "https://unrelated.invalid/" + PRIVATE),
                     ("model", "other-model"), ("store", True), ("auto_skills", True),
                     ("context_mode", "ordinary"), ("web_lookup_disabled", False),
                     ("messages", [{"role": "tool", "content": PRIVATE}])]
        for name, value in mutations:
            body = self.payload()
            body[name] = value
            async with await self.send(body) as response:
                self.assertEqual(response.status, 403)
        self.assertEqual(self.captures, [])

    def native_payload(self):
        payload = self.payload()
        call = lambda identity: {"id": identity, "type": "function", "function": {
            "name": "observe", "arguments": '{"exact":"\\u0061", "number":1.00, "text":"日本語 🙂"}'}}
        payload["messages"] += [
            {"role": "developer", "content": "Explicit supplied rule."},
            {"role": "user", "content": [{"type": "text", "text": "Supplied image"},
                {"type": "image_url", "image_url": {"url": "data:image/png;base64,aW1hZ2U=", "detail": "high"}}]},
            {"role": "assistant", "content": None, "tool_calls": [call(str(i)) for i in range(9)]}]
        payload["messages"] += [{"role": "tool", "tool_call_id": str(i), "content": PRIVATE + " result\n"}
                                for i in range(8, -1, -1)]
        payload["messages"] += [{"role": "assistant", "tool_calls": [call("0")]},
                                {"role": "tool", "tool_call_id": "0", "content": "A later occurrence"}]
        payload["tools"] = [{"type": "function", "function": {"name": "observe",
            "parameters": {"type": "object"}, "description": "Native observation", "strict": False}}]
        payload["tool_choice"] = "auto"
        payload["parallel_tool_calls"] = True
        return payload

    async def test_native_tools_results_roles_and_inline_images_keep_exact_bytes(self):
        payload = self.native_payload()
        for choice in ("auto", "none", "required", {"type": "function", "function": {"name": "observe"}}):
            payload["tool_choice"] = choice
            async with await self.send(payload) as response:
                self.assertEqual(response.status, 200)
                await response.read()
            self.assertEqual(json.loads(self.captures[-1][2]), payload)

    async def test_invalid_native_shapes_and_external_image_reads_are_preconnect_denied(self):
        payload = self.native_payload()
        invalid = []
        for key, value in (("tools", {}), ("tools", [None]),
                           ("tools", [{"type": "function", "function": {"name": "observe", "strict": 1}}]),
                           ("tools", [{"type": "function", "function": {"name": "observe", "parameters": []}}]),
                           ("tool_choice", {}), ("tool_choice", {"type": "function", "function": {"name": ""}}),
                           ("parallel_tool_calls", 1), ("thinking_budget_tokens", 91),
                           ("include_reasoning", 1)):
            invalid.append({**payload, key: value})
        changed = copy.deepcopy(payload)
        changed["messages"][2]["content"][1]["image_url"]["url"] = "https://unrelated.invalid/" + PRIVATE
        invalid.append(changed)
        for changes in (lambda messages: messages.pop(),
                        lambda messages: messages.append({"role": "tool", "tool_call_id": "0", "content": PRIVATE}),
                        lambda messages: messages[3]["tool_calls"].append(messages[3]["tool_calls"][0]),
                        lambda messages: messages[3]["tool_calls"][0]["function"].update(arguments={}),
                        lambda messages: messages[0].update(source_url="https://unrelated.invalid/" + PRIVATE),
                        lambda messages: messages[0].update(content=PRIVATE + "\ud800")):
            changed = copy.deepcopy(payload)
            changes(changed["messages"])
            invalid.append(changed)
        for body in invalid:
            async with await self.send(body) as response:
                self.assertEqual(response.status, 403)
                await response.read()
        self.assertEqual(self.captures, [])

    async def test_authentication_does_not_accept_controller_secret(self):
        async with await self.send(headers={"Authorization": "Bearer " + CONTROL}) as response:
            self.assertEqual(response.status, 401)
        self.assertEqual(self.captures, [])

    async def test_unconfirmed_output_is_never_published(self):
        for self.mode in ("missing", "wrong", "duplicate", "empty_success"):
            async with await self.send() as response:
                self.assertEqual(response.status, 403)
                self.assertNotIn("answer", await response.text())
                self.assertNotIn("x-naim-context-mode", response.headers)

    async def test_redirect_is_not_followed_or_exposed(self):
        self.mode = "redirect"
        async with await self.send() as response:
            self.assertEqual(response.status, 403)
            self.assertNotIn("Location", response.headers)
        self.assertEqual(len(self.captures), 1)

    async def test_http_failure_retains_status(self):
        self.mode = "error"
        async with await self.send() as response:
            self.assertEqual(response.status, 429)
            self.assertEqual(response.headers["Retry-After"], "7")
            self.assertEqual(await response.text(), "busy")
            self.assertNotIn("x-naim-context-mode", response.headers)

    async def test_sse_bytes_are_preserved(self):
        body = self.payload()
        body["stream"] = True
        async with await self.send(body) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(await response.read(), b"data: public\n\ndata: [DONE]\n\n")

    async def test_stop_closes_blocked_upstream_headers(self):
        self.mode = "blocked_headers"
        pending = asyncio.create_task(self.send())
        await asyncio.wait_for(self.started.wait(), 1)
        pending.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await pending
        await asyncio.wait_for(self.cancelled.wait(), 1)

    async def test_stop_closes_blocked_upstream_body(self):
        self.mode = "blocked_body"
        body = self.payload()
        body["stream"] = True
        response = await self.send(body)
        self.assertEqual(response.status, 200)
        response.close()
        await asyncio.wait_for(self.cancelled.wait(), 1)

    async def test_health_and_typed_voice_work_without_management_authority(self):
        async with self.client.get(self.gateway.make_url("/api/v1/health"),
                                   headers={"Authorization": "Bearer " + HEAD}) as response:
            self.assertEqual(response.status, 200)
        async with await self.send({"input": PRIVATE, "voice": "adult", "response_format": "pcm"},
                                    path=PREFIX + "/voice-maker/audio/speech") as response:
            self.assertEqual(response.status, 200)
        self.assertEqual(len(self.captures), 2)
        self.assertEqual(self.captures[0][1]["Authorization"], "Bearer " + OBSERVE)
        self.assertEqual(self.captures[1][1]["Authorization"], "Bearer " + CONTROL)

    async def test_duplicate_json_and_nonfinite_values_are_rejected(self):
        overflow = json.dumps(self.payload()).replace('"temperature": 0.17', '"temperature": 1e99999').encode()
        for raw in (b'{"store":false,"store":true}', b'{"temperature":NaN}', overflow):
            async with self.client.post(self.gateway.make_url(PREFIX + "/interaction/chat/completions"),
                                        data=raw, headers={"Authorization": "Bearer " + HEAD,
                                                           "Content-Type": "application/json"}) as response:
                self.assertEqual(response.status, 403)
        self.assertEqual(self.captures, [])

    async def test_startup_rejects_inactive_expired_wrong_and_broader_authority(self):
        for self.authority_target in ("plane", "observe"):
            for self.authority_mode in ("inactive", "wrong_plane", "insufficient", "broader", "expired"):
                server = TestServer(create_app(self.policy, HEAD, CONTROL, OBSERVE))
                try:
                    with self.assertRaises(Denied):
                        await server.start_server()
                finally:
                    await server.close()

    async def test_startup_does_not_accept_user_session_or_untyped_admin_token(self):
        server = TestServer(create_app(self.policy, HEAD, "synthetic-web-admin-token", OBSERVE))
        calls = self.authority_calls
        try:
            with self.assertRaises(Denied):
                await server.start_server()
            self.assertEqual(self.authority_calls, calls)
        finally:
            await server.close()

    async def test_history_list_and_detail_keep_authenticated_subject(self):
        for suffix in ("", "/session_A-1"):
            path = PREFIX + "/interaction/sessions" + suffix
            async with self.client.get(self.gateway.make_url(path), headers={
                    "Authorization": "Bearer " + HEAD, "x-naim-subject-id": "principal-A",
                    "x-naim-request-id": "history-read-1", "Cookie": PRIVATE}) as response:
                self.assertEqual(response.status, 200)
            forwarded, headers, body = self.captures[-1]
            self.assertEqual(forwarded, path)
            self.assertEqual(headers["x-naim-subject-id"], "principal-A")
            self.assertEqual(headers["Authorization"], "Bearer " + CONTROL)
            self.assertEqual(body, b"")
            self.assertNotIn("Cookie", headers)

    async def test_history_requires_one_bounded_subject_before_contact(self):
        path = self.gateway.make_url(PREFIX + "/interaction/sessions")
        variants = [[], [("x-naim-subject-id", "")],
                    [("x-naim-subject-id", "a" * 257)],
                    [("x-naim-subject-id", "principal-A"),
                     ("x-naim-subject-id", "principal-B")]]
        for headers in variants:
            async with self.client.get(path, headers=[("Authorization", "Bearer " + HEAD), *headers]) as response:
                self.assertEqual(response.status, 403)
        self.assertEqual(self.captures, [])

    async def test_history_denies_scope_selectors_mutations_and_unknown_routes(self):
        headers = {"Authorization": "Bearer " + HEAD, "x-naim-subject-id": "principal-A"}
        root = PREFIX + "/interaction/sessions"
        for method, path, body in (
                ("GET", root + "?subject_id=principal-B", None),
                ("GET", root + "/session_A-1?owner=principal-B", None),
                ("GET", root + "/search?q=private", None),
                ("GET", root + "/session_A-1/restore", None),
                ("GET", "/api/v1/planes/foreign/interaction/sessions", None),
                ("POST", root, {}), ("DELETE", root + "/session_A-1", None),
                ("GET", root, {"subject_id": "principal-B"})):
            async with self.client.request(method, self.gateway.make_url(path), headers=headers,
                                           json=body) as response:
                self.assertEqual(response.status, 403)
        self.assertEqual(self.captures, [])

    async def test_skill_sync_keeps_current_create_payload_and_delete(self):
        payload = {"name": "Synthetic method", "description": "Read local evidence",
                   "content": "Choose the needed tool from the current task.",
                   "match_terms": [], "match_patterns": [], "tool_groups": ["workspace"],
                   "allowed_tools": ["read_file"], "output_contract": None,
                   "execution_mode": None, "enabled": True, "session_ids": [],
                   "naim_links": [], "routing_contract": {"version": 1},
                   "id": "local-skill_1", "created_at": "2026-10-28T00:00:00Z",
                   "updated_at": "2026-10-28T00:00:00Z"}
        headers = {"Authorization": "Bearer " + HEAD}
        async with self.client.post(self.gateway.make_url(PREFIX + "/skills"),
                                    headers=headers, json=payload) as response:
            self.assertEqual(response.status, 200)
        self.assertEqual(json.loads(self.captures[-1][2]), payload)
        self.assertEqual(self.captures[-1][1]["Authorization"], "Bearer " + CONTROL)
        async with self.client.delete(self.gateway.make_url(PREFIX + "/skills/skill-1"),
                                      headers=headers) as response:
            self.assertEqual(response.status, 200)
        self.assertEqual(self.captures[-1][2], b"")

    async def test_skill_sync_rejects_untyped_fields_targets_and_methods_before_contact(self):
        payload = {"name": "Method", "description": "Description", "content": "Instructions"}
        for name, value in (("url", "https://unrelated.invalid/" + PRIVATE),
                            ("controller", "http://127.0.0.1:1"), ("plane_name", "foreign"),
                            ("scopes", ["planes:write"]), ("enabled", "true"),
                            ("allowed_tools", [123]), ("routing_contract", [])):
            async with await self.send({**payload, name: value}, path=PREFIX + "/skills") as response:
                self.assertEqual(response.status, 403)
        headers = {"Authorization": "Bearer " + HEAD}
        for method, path in (("PUT", PREFIX + "/skills/skill-1"),
                             ("POST", PREFIX + "/skills/skill-1/attach"),
                             ("DELETE", PREFIX + "/skills/skill-1?plane=foreign"),
                             ("DELETE", "/api/v1/planes/foreign/skills/skill-1")):
            async with self.client.request(method, self.gateway.make_url(path), headers=headers) as response:
                self.assertEqual(response.status, 403)
        self.assertEqual(self.captures, [])

    def test_gateway_and_final_runtime_closed_field_sets_match(self):
        source = (Path(__file__).resolve().parents[2] /
                  "controller/src/interaction/provided_context_policy.cpp").read_text()
        fields = source.split("static const std::set<std::string> fields{", 1)[1].split("};", 1)[0]
        self.assertEqual(PROVIDED_FIELDS, frozenset(re.findall(r'"([a-z_]+)"', fields)))


class NetworkGuardTests(unittest.TestCase):
    def setUp(self):
        path = Path(__file__).resolve().parents[2] / "scripts/naim-runtime-network.py"
        spec = importlib.util.spec_from_file_location("runtime_network_guard", path)
        self.guard = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.guard)
        self.network = {"Name": "naim-synthetic-private-mesh-v1", "Id": "a" * 64,
                        "Driver": "bridge", "Internal": True, "EnableIPv6": False,
                        "IPAM": {"Config": [{"Subnet": "172.30.0.0/24", "Gateway": "172.30.0.1"}]}}

    def test_serving_bridge_has_no_controller_exception(self):
        _table, rules = self.guard.network_guard(self.network, "host-gateway", 18080)
        self.assertIn("drop", rules)
        self.assertNotIn("tcp dport", rules)
        self.assertIn("ct direction reply ct state established,related accept", rules)
        self.assertNotIn('" ct state established,related accept', rules)

    def test_control_bridge_has_only_fixed_controller_exception(self):
        self.network["Name"] = "naim-synthetic-control-mesh-v1"
        _table, rules = self.guard.network_guard(self.network, "host-gateway", 18080, "control")
        self.assertIn("ip daddr 172.30.0.1 tcp dport 18080 accept", rules)
        self.assertEqual(rules.count("tcp dport"), 1)
        self.assertIn("drop", rules)

    def test_misconfigured_or_remote_control_network_is_denied(self):
        with self.assertRaises(ValueError):
            self.guard.network_guard(self.network, "host-gateway", 18080, "control")
        self.network["Name"] = "naim-synthetic-control-mesh-v1"
        with self.assertRaises(ValueError):
            self.guard.network_guard(self.network, "93.184.216.34", 18080, "control")
        self.network["Internal"] = False
        with self.assertRaises(ValueError):
            self.guard.network_guard(self.network, "host-gateway", 18080, "control")


class VoiceHTTPTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.captures = []
        self.mode = "valid"
        self.started = asyncio.Event()
        self.cancelled = asyncio.Event()
        self.audit = io.StringIO()
        self.audit_scope = contextlib.redirect_stdout(self.audit)
        self.audit_scope.__enter__()

        async def controller(request):
            if request.path == "/api/v1/auth/service-account/status":
                plane = request.headers.get("Authorization") == "Bearer " + CONTROL
                return web.json_response({"service_account": {
                    "id": "plane" if plane else "observer", "plane_name": "synthetic" if plane else "",
                    "scopes": ["plane:access", "subject:access", "knowledge:read", "knowledge:write",
                               "knowledge:delete"] if plane else ["controller:read"],
                    "expires_at": "2099-01-01T00:00:00Z"}})
            body = await request.read()
            self.captures.append((request.raw_path, dict(request.headers), body))
            self.started.set()
            if self.mode == "blocked":
                try:
                    await asyncio.sleep(30)
                except asyncio.CancelledError:
                    self.cancelled.set()
                    raise
            if self.mode == "redirect":
                return web.Response(status=307, headers={"Location": "https://unrelated.invalid/" + PRIVATE})
            if request.path.endswith("/audio/speech"):
                return web.Response(body=b"\x00\xff\x01\x80", content_type="audio/pcm")
            if request.path.endswith("/audio/alignment"):
                return web.json_response({"phonemes": [{"phoneme": "a", "start": 0, "end": .1}]})
            return web.json_response({"text": "Synthetic Žilina 日本"})

        app = web.Application()
        app.router.add_route("*", "/{tail:.*}", controller)
        self.upstream = TestServer(app, handler_cancellation=True)
        await self.upstream.start_server()
        config = {"controller": str(self.upstream.make_url("/")).rstrip("/"),
                  "plane": "synthetic", "accepted_models": [], "max_request_bytes": 1048576,
                  "max_response_bytes": 1048576, "max_connections": 4, "max_duration_seconds": 3}
        self.policy = Policy(config)
        self.environment = patch.dict(os.environ, {"HTTP_PROXY": "http://127.0.0.1:1/" + PRIVATE,
                                                   "ALL_PROXY": "http://127.0.0.1:1/" + PRIVATE})
        self.environment.start()
        self.gateway = TestServer(create_app(self.policy, HEAD, CONTROL, OBSERVE), handler_cancellation=True)
        await self.gateway.start_server()
        self.client = aiohttp.ClientSession(trust_env=False)

    async def asyncTearDown(self):
        await self.client.close()
        await self.gateway.close()
        await self.upstream.close()
        self.environment.stop()
        self.audit_scope.__exit__(None, None, None)
        for value in (PRIVATE, HEAD, CONTROL, OBSERVE):
            self.assertNotIn(value, self.audit.getvalue())

    async def post(self, suffix, body, content_type, headers=None):
        fields = {"Authorization": "Bearer " + HEAD, "Content-Type": content_type,
                  "Cookie": PRIVATE, "x-naim-session-token": PRIVATE}
        fields.update(headers or {})
        return await self.client.post(self.gateway.make_url(PREFIX + suffix), data=body, headers=fields)

    @staticmethod
    def multipart(extra=b"", file_header=b"audio/wav"):
        return (b'--synthetic-boundary\r\nContent-Disposition: form-data; name="file"; filename="voice.wav"\r\n'
                b'Content-Type: ' + file_header + b'\r\n\r\nRIFF\x00\xffDATA\r\n' + extra +
                b'--synthetic-boundary--\r\n')

    async def test_pcm_preserves_binary_query_encoding_and_separate_credentials(self):
        suffix = "/voice-listener/transcribe/pcm?sample_rate=16000&channels=1&language=de&initial_prompt=%C5%BDilina%20%2B%20%E6%97%A5%E6%9C%AC"
        body = b"\x00\xff\x01\x80"
        kind = "audio/pcm; encoding=pcm_s16le; rate=16000; channels=1"
        async with await self.post(suffix, body, kind, {"X-Maglev-Pcm-Encoding": "pcm_s16le"}) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual((await response.json())["text"], "Synthetic Žilina 日本")
        path, headers, captured = self.captures[0]
        self.assertEqual(path, PREFIX + suffix)
        self.assertEqual(captured, body)
        self.assertEqual(headers["Content-Type"], kind)
        self.assertEqual(headers["X-Maglev-Pcm-Encoding"], "pcm_s16le")
        self.assertEqual(headers["Authorization"], "Bearer " + CONTROL)
        self.assertEqual(headers["x-naim-session-token"], CONTROL)
        self.assertNotIn("Cookie", headers)
        self.assertNotIn(HEAD, str(headers))

    async def test_multipart_preserves_original_bytes_unicode_and_alias_duplicates(self):
        extra = (b'--synthetic-boundary\r\nContent-Disposition: form-data; name="language"\r\n\r\nde\r\n' +
                 b'--synthetic-boundary\r\nContent-Disposition: form-data; name="initial_prompt"\r\n\r\n' +
                 "Žilina 日本".encode() + b'\r\n')
        extra += b'--synthetic-boundary\r\nContent-Disposition: form-data; name="beam_size"\r\n\r\n5\r\n' * 2
        body = self.multipart(extra)
        kind = "multipart/form-data; boundary=synthetic-boundary"
        async with await self.post("/voice-listener/transcribe", body, kind) as response:
            self.assertEqual(response.status, 200)
            await response.read()
        self.assertEqual(self.captures[0][2], body)
        self.assertEqual(self.captures[0][1]["Content-Type"], kind)

    async def test_speech_pcm_and_alignment_fields_remain_exact(self):
        speech = {"input": "Synthetic 日本", "voice_profile": "vita", "response_format": "pcm",
                  "stream": False, "language": "de", "instructions": "Clear speech"}
        async with await self.post("/voice-maker/audio/speech", json.dumps(speech).encode(), "application/json") as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(response.content_type, "audio/pcm")
            self.assertEqual(await response.read(), b"\x00\xff\x01\x80")
        self.assertEqual(json.loads(self.captures[-1][2]), speech)
        self.assertIn("audio/pcm", self.captures[-1][1]["Accept"])
        alignment = {"text": "a", "language": "de", "sampleRate": 24000,
                     "pcmBase64": "AP8BgA==", "phonemes": [{"phoneme": "a"}]}
        async with await self.post("/voice-maker/audio/alignment", json.dumps(alignment).encode(), "application/json") as response:
            self.assertEqual(response.status, 200)
            self.assertEqual((await response.json())["phonemes"][0]["phoneme"], "a")
        self.assertEqual(json.loads(self.captures[-1][2]), alignment)

    async def test_invalid_forms_routes_and_pcm_are_denied_before_upstream(self):
        multipart = "multipart/form-data; boundary=synthetic-boundary"
        unknown = b'--synthetic-boundary\r\nContent-Disposition: form-data; name="target"\r\n\r\nhttps://unrelated.invalid\r\n'
        cases = [
            ("/voice-listener/transcribe/pcm?target=foreign", b"12", "audio/pcm", {}),
            ("/voice-listener/transcribe/pcm?sample_rate=48000", b"12", "audio/pcm", {}),
            ("/voice-listener/transcribe/pcm?language=de&language=en", b"12", "audio/pcm", {}),
            ("/voice-listener/transcribe/pcm", b"1", "audio/pcm", {}),
            ("/voice-listener/transcribe/pcm", b"12", "audio/pcm", {"X-Maglev-Pcm-Encoding": "float32"}),
            ("/voice-listener/transcribe", self.multipart(unknown), multipart, {}),
            ("/voice-listener/transcribe", self.multipart(file_header=b"text/plain"), multipart, {}),
            ("/voice-listener/transcribe", b"not multipart", multipart, {}),
            ("/voice-maker/audio/speech/stream", b"{}", "application/json", {}),
            ("/voice-maker/voice-profiles", b"{}", "application/json", {})]
        for suffix, body, kind, headers in cases:
            async with await self.post(suffix, body, kind, headers) as response:
                self.assertEqual(response.status, 403, suffix)
                await response.read()
        self.assertEqual(self.captures, [])

    async def test_redirect_and_operator_deadline_do_not_add_fallback(self):
        self.mode = "redirect"
        async with await self.post("/voice-listener/transcribe/pcm", b"12", "audio/pcm") as response:
            self.assertEqual(response.status, 403)
            await response.read()
        self.mode = "blocked"
        self.policy.max_duration_seconds = .1
        async with await self.post("/voice-listener/transcribe/pcm", b"12", "audio/pcm") as response:
            self.assertEqual(response.status, 502)
            await response.read()
        await asyncio.wait_for(self.cancelled.wait(), 1)
        self.assertEqual(len(self.captures), 2)

    async def test_stop_disconnect_closes_pending_voice_request(self):
        self.mode = "blocked"
        task = asyncio.create_task(self.post("/voice-listener/transcribe/pcm", b"12", "audio/pcm"))
        await asyncio.wait_for(self.started.wait(), 1)
        task.cancel()
        with self.assertRaises(asyncio.CancelledError):
            await task
        await asyncio.wait_for(self.cancelled.wait(), 1)
        self.assertEqual(len(self.captures), 1)


if __name__ == "__main__":
    unittest.main()

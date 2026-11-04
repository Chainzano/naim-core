"""Synthetic HTTP and native speech-frame controls; no alignment or model worker."""
import asyncio
from concurrent.futures import ThreadPoolExecutor
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import types
import unittest
from unittest.mock import patch

try:
    from aiohttp import ClientSession, WSMsgType, WSServerHandshakeError, web
    from aiohttp.test_utils import TestServer
except ImportError:
    print("The synthetic voice gateway test requires aiohttp")
    raise SystemExit(77)

if getattr(os, "geteuid", lambda: -1)() != 0:
    print("Operator-file controls require the isolated Linux root fixture")
    raise SystemExit(77)

spec = importlib.util.spec_from_file_location("voice_gateway", Path(__file__).with_name("gateway.py"))
gateway = importlib.util.module_from_spec(spec)
spec.loader.exec_module(gateway)
spec = importlib.util.spec_from_file_location("voice_model_gateway", Path(__file__).with_name("model_gateway.py"))
model_gateway = importlib.util.module_from_spec(spec)
spec.loader.exec_module(model_gateway)
spec = importlib.util.spec_from_file_location("service_key", Path(__file__).with_name("service_key.py"))
service_key = importlib.util.module_from_spec(spec)
spec.loader.exec_module(service_key)

TOKEN = "synthetic-voice-service-" + "7" * 40
CALLER = "synthetic-unrelated-controller-secret"


@unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0, "Operator-file checks run in the isolated Linux root fixture")
class VoiceServiceAuthTests(unittest.IsolatedAsyncioTestCase):
    async def asyncSetUp(self):
        self.root = tempfile.TemporaryDirectory(prefix="voice-auth-", dir="/run")
        self.key = Path(self.root.name) / "synthetic/active/token"
        self.key.parent.mkdir(parents=True)
        self.key.write_text(TOKEN)
        self.key.chmod(0o600)
        self.env = patch.dict(os.environ, {"NAIM_PLANE_NAME": "synthetic",
                                          "NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE": str(self.key),
                                          "HTTP_PROXY": "http://127.0.0.1:1/" + CALLER,
                                          "ALL_PROXY": "http://127.0.0.1:1/" + CALLER})
        self.env.start()
        self.key_scope = patch.object(service_key, "KEY_ROOT", Path(self.root.name))
        self.key_scope.start()
        self.key_module = patch.dict("sys.modules", {"service_key": service_key})
        self.key_module.start()
        self.captures = []
        self.model_captures = []
        self.backend_cancelled = asyncio.Event()
        self.backend_blocked = asyncio.Event()
        self.alignments = []
        self.redirect_url = None
        alignment = types.ModuleType("alignment")
        def align(payload):
            self.alignments.append(payload)
            return {"status": "ready", "cues": [{"phoneme": "a", "start": 0, "end": .1}]}
        alignment.align = align
        self.alignment_scope = patch.dict("sys.modules", {"alignment": alignment})
        self.alignment_scope.start()

        async def backend(request):
            self.captures.append((request.path, dict(request.headers), await request.read()))
            if request.path.endswith("/stream"):
                if self.redirect_url is not None:
                    raise web.HTTPFound(self.redirect_url)
                stream = web.WebSocketResponse()
                await stream.prepare(request)
                async for message in stream:
                    if message.type == WSMsgType.TEXT:
                        payload = json.loads(message.data)
                        if payload["type"] == "input.done":
                            await stream.send_json({"type": "audio.start", "sample_rate": 24000})
                            await stream.send_bytes(b"\x00\xff\x01\x80")
                            await stream.send_json({"type": "session.done"})
                        if payload["type"] == "block":
                            self.backend_blocked.set()
                            try:
                                await asyncio.sleep(30)
                            except asyncio.CancelledError:
                                self.backend_cancelled.set()
                                raise
                return stream
            return web.Response(body=b"\x00\xff\x01\x80", content_type="audio/pcm")

        app = web.Application()
        app.router.add_route("*", "/{tail:.*}", backend)
        self.backend = TestServer(app, handler_cancellation=True)
        await self.backend.start_server()
        self.urls = patch.multiple(model_gateway, INTERNAL_URL=str(self.backend.make_url("/")).rstrip("/"),
                                   BACKEND_URL=str(self.backend.make_url("/")).rstrip("/"))
        self.urls.start()
        app = model_gateway.create_app()
        @web.middleware
        async def capture_model_ingress(request, handler):
            self.model_captures.append((request.path, dict(request.headers), await request.read()))
            return await handler(request)
        app.middlewares.append(capture_model_ingress)
        # Keep private model-edge routes; only expensive alignment startup is replaced.
        app.on_startup.clear()
        app.on_cleanup.clear()
        async def start(app):
            app["client_session"] = model_gateway._transport_session()
            app["alignment_pool"] = ThreadPoolExecutor(max_workers=1)
            app["alignment_pending"] = 0
            app["alignment_ready"] = asyncio.get_running_loop().create_future()
            app["alignment_ready"].set_result({"status": "ready"})
        async def stop(app):
            await app["client_session"].close()
            app["alignment_pool"].shutdown(wait=True)
        app.on_startup.append(start)
        app.on_cleanup.append(stop)
        self.model_server = TestServer(app, handler_cancellation=True)
        await self.model_server.start_server()
        self.public_urls = patch.multiple(gateway,
            INTERNAL_URL=str(self.model_server.make_url("/")).rstrip("/"),
            BACKEND_URL=str(self.model_server.make_url("/")).rstrip("/"))
        self.public_urls.start()
        public_app = gateway.create_app()
        self.server = TestServer(public_app, handler_cancellation=True)
        await self.server.start_server()
        self.assertNotIn("alignment_pool", public_app)
        self.client = ClientSession(trust_env=False)

    async def asyncTearDown(self):
        await self.client.close()
        await self.server.close()
        await self.model_server.close()
        await self.backend.close()
        self.public_urls.stop()
        self.urls.stop()
        self.alignment_scope.stop()
        self.env.stop()
        self.key_module.stop()
        self.key_scope.stop()
        self.root.cleanup()

    async def test_missing_wrong_duplicate_and_controller_credentials_reject_before_backend(self):
        for headers in ({}, {"Authorization": "Bearer wrong"},
                        {"Authorization": "Bearer " + CALLER},
                        [("Authorization", "Bearer " + TOKEN), ("Authorization", "Bearer " + TOKEN)]):
            async with self.client.post(self.server.make_url("/v1/audio/speech"),
                                        json={"input": "Synthetic"}, headers=headers) as response:
                self.assertEqual(response.status, 401)
                await response.read()
            with self.assertRaises(WSServerHandshakeError) as error:
                await self.client.ws_connect(self.server.make_url("/v1/audio/speech/stream"), headers=headers)
            self.assertEqual(error.exception.status, 401)
        self.assertEqual(self.captures, [])

    async def test_http_binary_and_caller_credential_stripping(self):
        payload = {"input": "Synthetic 日本", "response_format": "pcm"}
        headers = {"Authorization": "Bearer " + TOKEN, "x-naim-session-token": CALLER,
                   "Cookie": CALLER, "Proxy-Authorization": CALLER,
                   "X-API-Key": CALLER, "X-Custom-Secret": CALLER}
        async with self.client.post(self.server.make_url("/v1/audio/speech"), json=payload,
                                    headers=headers) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual(await response.read(), b"\x00\xff\x01\x80")
        path, fields, body = self.captures[0]
        self.assertEqual(json.loads(body), payload)
        self.assertEqual(path, "/v1/audio/speech")
        self.assertEqual(fields["Content-Type"], "application/json")
        self.assertNotIn(TOKEN, str(fields))
        self.assertNotIn(CALLER, str(fields))
        model_path, model_fields, model_body = self.model_captures[0]
        self.assertEqual(model_path, path)
        self.assertEqual(model_body, body)
        self.assertEqual(model_fields["Content-Type"], "application/json")
        self.assertNotIn(TOKEN, str(model_fields))
        self.assertNotIn(CALLER, str(model_fields))

    async def test_native_ws_protocol_pcm_and_close_are_retained(self):
        async with self.client.ws_connect(self.server.make_url("/v1/audio/speech/stream"),
                                         headers={"Authorization": "Bearer " + TOKEN}) as stream:
            await stream.send_json({"type": "session.config", "voice": "vita", "language": "de",
                                    "response_format": "pcm", "stream_audio": True})
            await stream.send_json({"type": "input.text", "text": "Synthetic"})
            await stream.send_json({"type": "input.done"})
            self.assertEqual((await stream.receive_json(timeout=2))["sample_rate"], 24000)
            self.assertEqual((await stream.receive(timeout=2)).data, b"\x00\xff\x01\x80")
            self.assertEqual((await stream.receive_json(timeout=2))["type"], "session.done")
        self.assertNotIn(TOKEN, str(self.captures))

    async def test_alignment_auth_precedes_worker_access_and_health_stays_available(self):
        async with self.client.post(self.server.make_url("/v1/audio/alignment"), json={}) as response:
            self.assertEqual(response.status, 401)
        async with self.client.get(self.server.make_url("/health")) as response:
            self.assertEqual(response.status, 200)
            await response.read()
        self.assertEqual(len(self.captures), 1)
        payload = {"text": "a", "language": "de", "sampleRate": 24000,
                   "pcmBase64": "AP8BgA==", "phonemes": [{"phoneme": "a"}]}
        async with self.client.post(self.server.make_url("/v1/audio/alignment"), json=payload,
                                    headers={"Authorization": "Bearer " + TOKEN}) as response:
            self.assertEqual(response.status, 200)
            self.assertEqual((await response.json())["cues"][0]["phoneme"], "a")
        self.assertEqual(self.alignments, [payload])

    async def test_non_qwen_has_no_unrelated_ws_backend_and_keeps_http(self):
        with patch.dict(os.environ, {"NAIM_VOICE_MAKER_ENGINE": "omnivoice"}):
            with self.assertRaises(WSServerHandshakeError) as error:
                await self.client.ws_connect(self.server.make_url("/v1/audio/speech/stream"),
                                             headers={"Authorization": "Bearer " + TOKEN})
            self.assertEqual(error.exception.status, 501)
            self.assertEqual(self.captures, [])
            async with self.client.post(self.server.make_url("/v1/audio/speech"),
                                        json={"input": "Synthetic"},
                                        headers={"Authorization": "Bearer " + TOKEN}) as response:
                self.assertEqual(response.status, 200)
                self.assertEqual(await response.read(), b"\x00\xff\x01\x80")

    async def test_ws_redirects_cannot_leave_either_fixed_voice_hop(self):
        contacts = []
        async def unrelated(request):
            contacts.append(request.path_qs)
            return web.Response(text="synthetic-unrelated-sink")
        app = web.Application()
        app.router.add_route("*", "/{tail:.*}", unrelated)
        sink = TestServer(app)
        await sink.start_server()
        try:
            self.redirect_url = str(sink.make_url("/synthetic-private-canary"))
            # First test both real private/public hops. Then let a compromised
            # model edge itself return a redirect to the public gateway.
            for direct in (False, True):
                fields = {"BACKEND_URL": str(self.backend.make_url("/")).rstrip("/") if direct else gateway.BACKEND_URL}
                with patch.multiple(gateway, **fields):
                    with self.assertRaises(WSServerHandshakeError) as error:
                        await self.client.ws_connect(self.server.make_url("/v1/audio/speech/stream"),
                            headers={"Authorization": "Bearer " + TOKEN})
                    self.assertEqual(error.exception.status, 503)
                self.assertEqual(contacts, [])
        finally:
            await sink.close()

    async def test_ws_stop_closes_blocked_backend(self):
        stream = await self.client.ws_connect(self.server.make_url("/v1/audio/speech/stream"),
                                              headers={"Authorization": "Bearer " + TOKEN})
        await stream.send_json({"type": "block"})
        await asyncio.wait_for(self.backend_blocked.wait(), 1)
        await stream.close()
        await asyncio.wait_for(self.backend_cancelled.wait(), 2)

    def test_operator_file_missing_permissions_symlink_fifo_and_empty_fail_closed(self):
        for kind in ("missing", "permissions", "symlink", "fifo", "empty"):
            self.key.unlink(missing_ok=True)
            if kind == "permissions":
                self.key.write_text(TOKEN)
                self.key.chmod(0o644)
            elif kind == "symlink":
                other = Path(self.root.name) / "other"
                other.write_text(TOKEN)
                other.chmod(0o600)
                self.key.symlink_to(other)
            elif kind == "fifo":
                os.mkfifo(self.key, 0o600)
            elif kind == "empty":
                self.key.write_text("")
                self.key.chmod(0o600)
            with self.assertRaises((ValueError, OSError)):
                gateway.create_app()
        self.key.unlink(missing_ok=True)
        self.key.write_text(TOKEN)
        self.key.chmod(0o600)

    async def test_plane_binding_and_explicit_rotation_retain_model_service(self):
        with patch.dict(os.environ, {"NAIM_PLANE_NAME": "foreign"}):
            with self.assertRaises(ValueError):
                gateway.create_app()
        old = service_key.read_service_token("synthetic", str(self.key))
        self.assertEqual(service_key.prepare_service_token("synthetic"), self.key)
        self.assertEqual(service_key.read_service_token("synthetic", str(self.key)), old)
        service_key.prepare_service_token("synthetic", rotate=True)
        current = service_key.read_service_token("synthetic", str(self.key))
        self.assertNotEqual(current, old)
        for token, status in ((old, 401), (current, 200)):
            async with self.client.post(self.server.make_url("/v1/audio/speech"),
                    json={"input": "Synthetic"},
                    headers={"Authorization": "Bearer " + token.decode()}) as response:
                self.assertEqual(response.status, status)
                await response.read()
        self.assertEqual(len(self.captures), 1)
        self.assertNotIn(current.decode(), str(self.captures))
        self.assertEqual(self.key.stat().st_mode & 0o777, 0o640)
        self.assertEqual(self.key.stat().st_gid, 10002)



@unittest.skipUnless(getattr(os, "geteuid", lambda: -1)() == 0, "Operator-file checks use the isolated Linux root fixture")
class VoiceStartupTests(unittest.TestCase):
    def test_model_rejects_every_key_path_before_any_process_start(self):
        spec = importlib.util.spec_from_file_location("voice_entrypoint", Path(__file__).with_name("entrypoint.py"))
        entrypoint = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(entrypoint)
        with tempfile.TemporaryDirectory(prefix="voice-startup-", dir="/run") as root:
            invalid = Path(root) / "invalid"
            invalid.write_text("short")
            invalid.chmod(0o600)
            for value in ("", str(Path(root) / "missing"), str(invalid)):
                with patch.dict(os.environ, {"NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE": value}), \
                     patch.object(entrypoint.subprocess, "Popen") as spawn:
                    with self.assertRaises((ValueError, OSError)):
                        entrypoint.main()
                    spawn.assert_not_called()

    def test_both_engines_keep_model_edge_and_loopback_backends_key_free(self):
        spec = importlib.util.spec_from_file_location("voice_entrypoint", Path(__file__).with_name("entrypoint.py"))
        entrypoint = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(entrypoint)
        calls = []
        class Process:
            def __init__(self, args, **kwargs):
                calls.append((args, kwargs))
                self.gateway = args[-1] == entrypoint.MODEL_EDGE
                self.returncode = 3 if self.gateway else None
            def poll(self):
                return 3 if self.gateway else None
            def terminate(self):
                pass
            def wait(self, timeout):
                return 0
        with tempfile.TemporaryDirectory(prefix="voice-startup-", dir="/run") as root:
            key = Path(root) / "key"
            key.write_text(TOKEN)
            key.chmod(0o600)
            for engine in ("omnivoice", "qwen3-tts-vllm-omni"):
                calls.clear()
                with patch.dict(os.environ, {}, clear=True), \
                     patch.object(entrypoint, "ENGINE", engine), \
                     patch.object(entrypoint.importlib.util, "find_spec", return_value=object()), \
                     patch.object(entrypoint, "_deploy_config", return_value=Path(root) / "synthetic.yaml"), \
                     patch.object(entrypoint, "_wait_until_ready"), \
                     patch.object(entrypoint.subprocess, "Popen", Process), \
                     patch.object(entrypoint.signal, "signal"):
                    self.assertEqual(entrypoint.main(), 3)
                self.assertEqual(len(calls), 2 if engine == "omnivoice" else 3)
                server, edge = calls[-2:]
                self.assertEqual(server[0][-1], entrypoint.SERVER)
                self.assertEqual(server[1]["env"]["HOST"], "127.0.0.1")
                for _, fields in calls[:-1]:
                    self.assertNotIn("NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE", fields["env"])
                self.assertNotIn("NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE", edge[1]["env"])
                self.assertEqual(edge[1]["env"]["NAIM_VOICE_MAKER_INTERNAL_URL"], "http://127.0.0.1:18153")
                self.assertEqual(edge[1]["env"]["HOST"], "0.0.0.0")
                self.assertNotEqual(server[1]["env"]["PORT"], edge[1]["env"]["PORT"])
                self.assertEqual(edge[0][-1], entrypoint.MODEL_EDGE)


if __name__ == "__main__":
    unittest.main()

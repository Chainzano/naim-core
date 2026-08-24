#!/usr/bin/env python3
"""Tests for the Voice Maker public gateway."""

import asyncio
import importlib.util
import sys
import types
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
GATEWAY_PATH = ROOT / "runtime" / "voice-maker" / "gateway.py"


class _FakeResponse:
    def __init__(self, *, status=200, reason="OK", headers=None, chunks=None):
        self.status = status
        self.reason = reason
        self.headers = headers or {"Content-Type": "audio/pcm"}
        self.content = self
        self.chunks = chunks or [b"pcm"]

    async def iter_chunked(self, _size):
        for chunk in self.chunks:
            yield chunk


class _FakeRequestContext:
    def __init__(self, response):
        self.response = response

    async def __aenter__(self):
        return self.response

    async def __aexit__(self, _type, _value, _traceback):
        return False


class _FakeSession:
    def __init__(self):
        self.call = None

    def request(self, method, target, **kwargs):
        self.call = (method, target, kwargs)
        return _FakeRequestContext(_FakeResponse())


class _FakeStreamResponse:
    def __init__(self, **kwargs):
        self.kwargs = kwargs
        self.body = bytearray()
        self.prepared = False
        self.finished = False

    async def prepare(self, _request):
        self.prepared = True

    async def write(self, chunk):
        self.body.extend(chunk)

    async def write_eof(self):
        self.finished = True


def _load_gateway():
    web = types.SimpleNamespace(
        StreamResponse=_FakeStreamResponse,
        json_response=lambda payload, status=200: (status, payload),
    )
    aiohttp = types.ModuleType("aiohttp")
    aiohttp.ClientSession = object
    aiohttp.ClientTimeout = object
    aiohttp.WSMsgType = types.SimpleNamespace()
    aiohttp.web = web
    spec = importlib.util.spec_from_file_location("voice_maker_gateway", GATEWAY_PATH)
    module = importlib.util.module_from_spec(spec)
    with mock.patch.dict(sys.modules, {"aiohttp": aiohttp}):
        spec.loader.exec_module(module)
    module.web = web
    return module


class VoiceMakerGatewayTests(unittest.TestCase):
    def test_proxy_forwards_a_bounded_request_as_a_fixed_body(self):
        gateway = _load_gateway()
        session = _FakeSession()

        class Request:
            app = {"client_session": session}
            rel_url = types.SimpleNamespace(path_qs="/v1/audio/speech")
            method = "POST"
            headers = {
                "Content-Type": "application/json",
                "Content-Length": "17",
                "Connection": "keep-alive",
            }

            async def read(self):
                return b'{"input":"test"}'

        response = asyncio.run(gateway.proxy_http(Request()))

        self.assertEqual(session.call[0], "POST")
        self.assertEqual(session.call[2]["data"], b'{"input":"test"}')
        self.assertEqual(
            session.call[2]["headers"],
            {"Content-Type": "application/json"},
        )
        self.assertTrue(response.prepared)
        self.assertTrue(response.finished)
        self.assertEqual(response.body, b"pcm")


if __name__ == "__main__":
    unittest.main()

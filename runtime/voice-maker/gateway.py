#!/usr/bin/env python3
"""Authenticated HTTP and WebSocket gateway for the Voice Maker runtime."""

import asyncio
import hmac
import os
from contextlib import suppress

from aiohttp import ClientSession, ClientTimeout, DummyCookieJar, TraceConfig, WSMsgType, web


HOST = os.environ.get("HOST", "0.0.0.0")
PORT = int(os.environ.get("PORT", os.environ.get("NAIM_VOICE_MAKER_PORT", "18150")))
INTERNAL_URL = os.environ.get(
    "NAIM_VOICE_MAKER_INTERNAL_URL", "http://127.0.0.1:18152"
).rstrip("/")
BACKEND_URL = os.environ.get(
    "QWEN3_TTS_BACKEND_URL", "http://127.0.0.1:18151"
).rstrip("/")
STREAM_PATH = "/v1/audio/speech/stream"
HOP_BY_HOP_HEADERS = {
    "connection",
    "content-length",
    "keep-alive",
    "proxy-authenticate",
    "proxy-authorization",
    "te",
    "trailer",
    "transfer-encoding",
    "upgrade",
}


def load_service_token():
    from service_key import read_service_token

    return read_service_token(os.environ.get("NAIM_PLANE_NAME", ""),
                              os.environ.get("NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE", ""))


@web.middleware
async def service_authentication(request, handler):
    # The existing container health probe has no credential. It carries no caller data.
    if request.method == "GET" and request.path == "/health" and not request.query_string:
        return await handler(request)
    values = request.headers.getall("Authorization", [])
    try:
        expected = b"Bearer " + load_service_token()
    except (OSError, ValueError):
        return web.json_response({"status": "unavailable"}, status=503)
    if len(values) != 1 or not hmac.compare_digest(values[0].encode("utf-8"), expected):
        return web.json_response({"status": "unauthorized"}, status=401)
    return await handler(request)


def _websocket_backend_url():
    if BACKEND_URL.startswith("https://"):
        return "wss://" + BACKEND_URL.removeprefix("https://") + STREAM_PATH
    if BACKEND_URL.startswith("http://"):
        return "ws://" + BACKEND_URL.removeprefix("http://") + STREAM_PATH
    raise ValueError("QWEN3_TTS_BACKEND_URL must use http or https")


def _request_headers(headers):
    # Body framing belongs to aiohttp. The voice protocol needs only its media type.
    return {"Content-Type": headers["Content-Type"]} if "Content-Type" in headers else {}


def _response_headers(headers):
    return {
        name: value
        for name, value in headers.items()
        if name.lower() not in HOP_BY_HOP_HEADERS and name.lower() not in {
            "host", "authorization", "x-naim-session-token", "cookie", "set-cookie",
            "x-naim-voice-maker-service-token", "proxy-connection"}
    }


async def _copy_client_messages(client, upstream):
    async for message in client:
        if message.type == WSMsgType.TEXT:
            await upstream.send_str(message.data)
        elif message.type == WSMsgType.BINARY:
            await upstream.send_bytes(message.data)
        elif message.type == WSMsgType.ERROR:
            raise client.exception() or RuntimeError("Voice stream client failed")
        elif message.type in (WSMsgType.CLOSE, WSMsgType.CLOSED):
            break


async def _copy_backend_messages(upstream, client):
    async for message in upstream:
        if message.type == WSMsgType.TEXT:
            await client.send_str(message.data)
        elif message.type == WSMsgType.BINARY:
            await client.send_bytes(message.data)
        elif message.type == WSMsgType.ERROR:
            raise upstream.exception() or RuntimeError("Voice stream backend failed")
        elif message.type in (WSMsgType.CLOSE, WSMsgType.CLOSED):
            break


async def proxy_speech_stream(request):
    engine = os.environ.get("NAIM_VOICE_MAKER_ENGINE", "qwen3-tts-vllm-omni").strip().lower()
    if engine not in {"qwen3-tts", "qwen3-tts-vllm-omni", "qwen3_tts_vllm_omni"}:
        return web.json_response({"status": "unavailable", "reason": "streaming_not_supported"}, status=501)
    session = request.app["client_session"]
    try:
        upstream = await session.ws_connect(
            _websocket_backend_url(),
            autoping=True,
            heartbeat=20,
            max_msg_size=0,
        )
    except Exception as error:
        return web.json_response(
            {
                "status": "error",
                "message": "voice stream backend is unavailable: " + str(error),
            },
            status=503,
        )

    client = web.WebSocketResponse(autoping=True, heartbeat=20, max_msg_size=0)
    await client.prepare(request)
    tasks = {
        asyncio.create_task(_copy_client_messages(client, upstream)),
        asyncio.create_task(_copy_backend_messages(upstream, client)),
    }
    try:
        done, pending = await asyncio.wait(tasks, return_when=asyncio.FIRST_COMPLETED)
        for task in done:
            task.result()
        for task in pending:
            task.cancel()
        for task in pending:
            with suppress(asyncio.CancelledError):
                await task
    finally:
        for task in tasks:
            if not task.done():
                task.cancel()
        await upstream.close()
        await client.close()
    return client


async def health(request):
    async with request.app["client_session"].get(INTERNAL_URL + "/health", allow_redirects=False) as response:
        ready = response.status == 200
        return web.json_response({"status": "ok" if ready else "unavailable"}, status=200 if ready else 503)


async def proxy_http(request):
    session = request.app["client_session"]
    target = INTERNAL_URL + request.rel_url.path_qs
    try:
        body = await request.read()
        async with session.request(
            request.method,
            target,
            headers=_request_headers(request.headers),
            data=body,
            allow_redirects=False,
        ) as upstream:
            if 300 <= upstream.status < 400:
                return web.json_response({"status": "unavailable"}, status=503)
            response = web.StreamResponse(
                status=upstream.status,
                reason=upstream.reason,
                headers=_response_headers(upstream.headers),
            )
            await response.prepare(request)
            async for chunk in upstream.content.iter_chunked(16 * 1024):
                await response.write(chunk)
            await response.write_eof()
            return response
    except Exception as error:
        return web.json_response(
            {"status": "error", "message": "voice maker is unavailable: " + str(error)},
            status=503,
        )


async def _reject_redirect(_session, _context, _parameters):
    raise ValueError("Voice redirects are not allowed")


def _transport_session():
    trace = TraceConfig()
    trace.on_request_redirect.append(_reject_redirect)
    return ClientSession(timeout=ClientTimeout(total=None, connect=10), trust_env=False,
                         cookie_jar=DummyCookieJar(), trace_configs=[trace])


async def _create_session(app):
    app["client_session"] = _transport_session()


async def _close_session(app):
    await app["client_session"].close()


def create_app():
    app = web.Application(client_max_size=16 * 1024 * 1024, middlewares=[service_authentication])
    load_service_token()
    app.on_startup.append(_create_session)
    app.on_cleanup.append(_close_session)
    app.router.add_get("/health", health)
    app.router.add_get(STREAM_PATH, proxy_speech_stream)
    app.router.add_route("*", "/{path:.*}", proxy_http)
    return app


if __name__ == "__main__":
    web.run_app(create_app(), host=HOST, port=PORT, print=None, handler_cancellation=True)

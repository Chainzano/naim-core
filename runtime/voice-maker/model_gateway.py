#!/usr/bin/env python3
"""Key-free private HTTP, WebSocket and alignment edge for model workers."""

import asyncio
import concurrent.futures
import multiprocessing
import os
from contextlib import suppress

from aiohttp import ClientSession, ClientTimeout, DummyCookieJar, TraceConfig, WSMsgType, web


HOST = os.environ.get("HOST", "0.0.0.0")
PORT = int(os.environ.get("PORT", os.environ.get("NAIM_VOICE_MAKER_PORT", "18152")))
INTERNAL_URL = os.environ.get(
    "NAIM_VOICE_MAKER_INTERNAL_URL", "http://127.0.0.1:18153"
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
    from alignment import warmup

    app["alignment_pool"] = concurrent.futures.ProcessPoolExecutor(
        max_workers=1, mp_context=multiprocessing.get_context("spawn")
    )
    app["alignment_pending"] = 0
    app["alignment_ready"] = asyncio.get_running_loop().run_in_executor(
        app["alignment_pool"], warmup
    )


async def _close_session(app):
    await app["client_session"].close()
    app["alignment_pool"].shutdown(wait=False, cancel_futures=True)


async def align_audio(request):
    from alignment import align

    app = request.app
    ready = app["alignment_ready"]
    if not ready.done() or ready.cancelled() or ready.exception() is not None:
        return web.json_response({"status": "unavailable", "reason": "alignment_not_ready"}, status=503)
    if app["alignment_pending"] >= 4:
        return web.json_response({"status": "unavailable", "reason": "alignment_busy"}, status=503)
    try:
        payload = await request.json()
        if not isinstance(payload, dict):
            raise ValueError("alignment request must be an object")
    except (ValueError, TypeError):
        return web.json_response({"status": "unavailable", "reason": "invalid_alignment_request"}, status=400)
    app["alignment_pending"] += 1
    future = asyncio.get_running_loop().run_in_executor(app["alignment_pool"], align, payload)
    # A disconnected caller must not free a queue slot while its GPU work still runs.
    future.add_done_callback(lambda _: app.__setitem__("alignment_pending", app["alignment_pending"] - 1))
    try:
        result = await asyncio.wait_for(asyncio.shield(future), timeout=20)
        return web.json_response(result)
    except asyncio.TimeoutError:
        return web.json_response({"status": "unavailable", "reason": "alignment_timeout"}, status=503)
    except Exception:
        return web.json_response({"status": "unavailable", "reason": "alignment_worker_failed"}, status=503)


async def alignment_status(request):
    ready = request.app["alignment_ready"]
    if not ready.done() or ready.cancelled():
        return web.json_response({"status": "warming"})
    if ready.exception() is not None:
        return web.json_response({"status": "unavailable", "reason": str(ready.exception())[:240]})
    return web.json_response({**ready.result(), "pending": request.app["alignment_pending"]})


def create_app():
    app = web.Application(client_max_size=16 * 1024 * 1024)
    app.on_startup.append(_create_session)
    app.on_cleanup.append(_close_session)
    app.router.add_get("/health", health)
    app.router.add_get(STREAM_PATH, proxy_speech_stream)
    app.router.add_post("/v1/audio/alignment", align_audio)
    app.router.add_get("/v1/audio/alignment/status", alignment_status)
    app.router.add_route("*", "/{path:.*}", proxy_http)
    return app


if __name__ == "__main__":
    web.run_app(create_app(), host=HOST, port=PORT, print=None, handler_cancellation=True)

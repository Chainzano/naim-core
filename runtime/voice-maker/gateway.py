#!/usr/bin/env python3
"""Public HTTP and WebSocket gateway for the Voice Maker runtime."""

import asyncio
import os
from contextlib import suppress

from aiohttp import ClientSession, ClientTimeout, WSMsgType, web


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


def _websocket_backend_url():
    if BACKEND_URL.startswith("https://"):
        return "wss://" + BACKEND_URL.removeprefix("https://") + STREAM_PATH
    if BACKEND_URL.startswith("http://"):
        return "ws://" + BACKEND_URL.removeprefix("http://") + STREAM_PATH
    raise ValueError("QWEN3_TTS_BACKEND_URL must use http or https")


def _forward_headers(headers):
    return {
        name: value
        for name, value in headers.items()
        if name.lower() not in HOP_BY_HOP_HEADERS and name.lower() != "host"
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


async def proxy_http(request):
    session = request.app["client_session"]
    target = INTERNAL_URL + request.rel_url.path_qs
    try:
        body = await request.read()
        async with session.request(
            request.method,
            target,
            headers=_forward_headers(request.headers),
            data=body,
            allow_redirects=False,
        ) as upstream:
            response = web.StreamResponse(
                status=upstream.status,
                reason=upstream.reason,
                headers=_forward_headers(upstream.headers),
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


async def _create_session(app):
    app["client_session"] = ClientSession(timeout=ClientTimeout(total=None, connect=10))


async def _close_session(app):
    await app["client_session"].close()


def create_app():
    app = web.Application(client_max_size=16 * 1024 * 1024)
    app.on_startup.append(_create_session)
    app.on_cleanup.append(_close_session)
    app.router.add_get(STREAM_PATH, proxy_speech_stream)
    app.router.add_route("*", "/{path:.*}", proxy_http)
    return app


if __name__ == "__main__":
    web.run_app(create_app(), host=HOST, port=PORT, print=None)

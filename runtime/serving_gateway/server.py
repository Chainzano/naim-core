#!/usr/bin/env python3
"""Fixed-plane internal transport. This service has no public network route."""
from __future__ import annotations

import argparse
import asyncio
import hmac
import json
import os
import stat
import time
from datetime import datetime, timezone
from pathlib import Path

import aiohttp
from aiohttp import web

if __package__:
    from .policy import Denied, PCM_ENCODINGS, Policy, parse_object
else:
    from policy import Denied, PCM_ENCODINGS, Policy, parse_object

# NAIM access keys. Keys issued before the key unification keep their prefix.
ACCESS_KEY_PREFIXES = ("naim_key_", "naim_sa_", "naim_mcp_")


def operator_file(path, secret=False):
    """Deployment mounts this root-controlled directory read-only."""
    path = Path(path)
    if not path.is_absolute():
        raise Denied("An absolute operator configuration path is required")
    for parent in [path.parent, *path.parents[1:]]:
        row = parent.lstat()
        if not stat.S_ISDIR(row.st_mode) or row.st_uid != 0 or row.st_mode & 0o022:
            raise Denied("A root-controlled configuration directory is required")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as handle:
        row = os.fstat(handle.fileno())
        if not stat.S_ISREG(row.st_mode) or row.st_uid != 0 or row.st_mode & 0o022:
            raise Denied("A root-controlled configuration file is required")
        if secret and row.st_mode & 0o007:
            raise Denied("Transport credentials must not be public")
        return handle.read(1024 * 1024 + 1)


def load_configuration(path):
    config = parse_object(operator_file(path))
    required = {"controller", "plane", "accepted_models", "max_request_bytes",
                "max_response_bytes", "max_duration_seconds", "max_connections",
                "serving_token_file", "controller_token_file", "controller_read_token_file"}
    if set(config) != required:
        raise Denied("Unsupported serving configuration")
    secrets = []
    for name in ("serving_token_file", "controller_token_file", "controller_read_token_file"):
        value = operator_file(config[name], secret=True).decode("ascii").strip()
        if not 32 <= len(value) <= 16384 or any(char.isspace() for char in value):
            raise Denied("Invalid transport credential")
        secrets.append(value)
    if len(set(secrets)) != len(secrets):
        raise Denied("Separate serving and controller credentials are required")
    return Policy(config), *secrets


class Gateway:
    def __init__(self, policy, serving_token, controller_token, controller_read_token):
        self.policy = policy
        self.serving_token = serving_token
        self.controller_token = controller_token
        self.controller_read_token = controller_read_token
        self.active = 0
        self.session = None

    async def start(self, _app):
        self.session = aiohttp.ClientSession(
            timeout=aiohttp.ClientTimeout(total=self.policy.max_duration_seconds),
            cookie_jar=aiohttp.DummyCookieJar(), trust_env=False,
            auto_decompress=False, skip_auto_headers={"User-Agent", "Accept-Encoding"},
            connector=aiohttp.TCPConnector(limit=self.policy.max_connections))
        try:
            await self.validate_credential(self.controller_token, self.policy.plane,
                                           {"plane:access", "subject:access", "knowledge:read",
                                            "knowledge:write", "knowledge:delete"})
            await self.validate_credential(self.controller_read_token, "", {"controller:read"})
        except BaseException:
            await self.session.close()
            raise

    async def validate_credential(self, token, plane, expected_scopes):
        if not token.startswith(ACCESS_KEY_PREFIXES):
            raise Denied("A scoped service credential is required")
        async with self.session.get(
                self.policy.controller + "/api/v1/auth/service-account/status",
                headers={"Authorization": "Bearer " + token}, allow_redirects=False) as response:
            if response.status != 200 or response.content_type != "application/json":
                raise Denied("The serving credential could not be verified")
            raw = bytearray()
            async for chunk in response.content.iter_chunked(8192):
                raw.extend(chunk)
                if len(raw) > 65536:
                    raise Denied("The credential response is too large")
            payload = parse_object(raw)
        if set(payload) != {"service_account"}:
            raise Denied("Invalid credential response")
        account = payload["service_account"]
        if not isinstance(account, dict) or set(account) != {"id", "plane_name", "scopes", "expires_at"}:
            raise Denied("Invalid credential response")
        scopes = account["scopes"]
        if (not isinstance(account["id"], str) or not account["id"] or account["plane_name"] != plane
                or not isinstance(scopes, list) or not all(isinstance(scope, str) for scope in scopes)
                or len(scopes) != len(set(scopes)) or set(scopes) != expected_scopes):
            raise Denied("The serving credential has unexpected authority")
        try:
            expires = datetime.fromisoformat(account["expires_at"].replace("Z", "+00:00"))
            if expires.tzinfo is None or expires <= datetime.now(timezone.utc):
                raise ValueError("expired")
        except (ValueError, TypeError, AttributeError) as error:
            raise Denied("The serving credential is expired or invalid") from error

    async def stop(self, _app):
        await self.session.close()

    async def handle(self, request):
        values = request.headers.getall("Authorization", [])
        if len(values) != 1 or not hmac.compare_digest(values[0].encode(), ("Bearer " + self.serving_token).encode()):
            return web.json_response({"error": "serving_authentication_required"}, status=401)
        if self.active >= self.policy.max_connections:
            return web.json_response({"error": "serving_capacity"}, status=503)
        self.active += 1
        started = time.monotonic()
        kind = "denied"
        status = 500
        response = None
        try:
            async with asyncio.timeout(self.policy.max_duration_seconds):
                body = await request.read()
                route = self.policy.route(request.method, request.raw_path, body, request.content_type,
                                          request.headers.get("Content-Type"))
                kind = route.kind
                token = self.controller_read_token if route.credential == "observe" else self.controller_token
                headers = {"Authorization": "Bearer " + token,
                           "x-naim-session-token": token,
                           "Accept": "text/event-stream" if route.stream else "application/json"}
                if body:
                    headers["Content-Type"] = request.headers["Content-Type"]
                if route.kind == "speech":
                    headers["Accept"] = "audio/pcm, audio/wav, application/json"
                if route.kind == "asr_pcm":
                    encoding = request.headers.getall("X-Maglev-Pcm-Encoding", [])
                    if len(encoding) > 1 or (encoding and encoding[0] not in PCM_ENCODINGS):
                        raise Denied("Invalid PCM encoding")
                    if encoding:
                        headers["X-Maglev-Pcm-Encoding"] = encoding[0]
                # These fields retain the established authenticated Head context.
                # They do not give management scope or external release authority.
                for name in ("x-naim-subject-id", "x-naim-request-id"):
                    values = request.headers.getall(name, [])
                    limit = 256 if name == "x-naim-subject-id" else 512
                    if (len(values) > 1 or
                            (values and (not values[0] or len(values[0].encode("utf-8")) > limit or
                                         any(ord(char) < 32 or ord(char) == 127 for char in values[0])))):
                        raise Denied("Invalid internal identity header")
                    if values:
                        headers[name] = values[0]
                if route.subject_required and "x-naim-subject-id" not in headers:
                    raise Denied("An authenticated subject is required")
                async with self.session.request(request.method, self.policy.controller + route.path,
                                                data=body, headers=headers, allow_redirects=False) as upstream:
                    if 300 <= upstream.status < 400:
                        raise Denied("Controller redirects are not allowed")
                    if route.require_ack and 200 <= upstream.status < 300:
                        acknowledgement = upstream.headers.getall("x-naim-context-mode", [])
                        expected_type = "text/event-stream" if route.stream else "application/json"
                        if (upstream.status != 200 or acknowledgement != ["provided_only"]
                                or upstream.content_type != expected_type):
                            raise Denied("The final controller did not confirm provided context")
                    response_headers = {}
                    for name in ("Content-Type", "Content-Encoding", "Retry-After"):
                        if name in upstream.headers:
                            response_headers[name] = upstream.headers[name]
                    if route.require_ack and upstream.status == 200:
                        response_headers["x-naim-context-mode"] = "provided_only"
                    response = web.StreamResponse(status=upstream.status, headers=response_headers)
                    status = upstream.status
                    await response.prepare(request)
                    count = 0
                    async for chunk in upstream.content.iter_chunked(8192):
                        count += len(chunk)
                        if count > self.policy.max_response_bytes:
                            raise Denied("The operator response limit was exceeded")
                        await response.write(chunk)
                    await response.write_eof()
                    return response
        except Denied:
            status = 403
            if response is not None and response.prepared:
                if request.transport is not None:
                    request.transport.close()
                return response
            return web.json_response({"error": "serving_operation_denied"}, status=status)
        except (aiohttp.ClientError, TimeoutError, OSError):
            status = 502
            if response is not None and response.prepared:
                if request.transport is not None:
                    request.transport.close()
                return response
            return web.json_response({"error": "serving_transport_failed"}, status=status)
        except asyncio.CancelledError:
            status = 499
            raise
        finally:
            self.active -= 1
            # Do not log paths, headers, messages, credentials or response bodies.
            print(json.dumps({"kind": kind, "status": status,
                              "elapsedMs": round((time.monotonic() - started) * 1000)}), flush=True)


def create_app(policy, serving_token, controller_token, controller_read_token):
    gateway = Gateway(policy, serving_token, controller_token, controller_read_token)
    app = web.Application(client_max_size=policy.max_request_bytes)
    app.on_startup.append(gateway.start)
    app.on_cleanup.append(gateway.stop)
    app.router.add_route("*", "/{tail:.*}", gateway.handle)
    return app


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--config", required=True)
    parser.add_argument("--host", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=18161)
    args = parser.parse_args()
    policy, serving_token, controller_token, controller_read_token = load_configuration(args.config)
    web.run_app(create_app(policy, serving_token, controller_token, controller_read_token), host=args.host,
                port=args.port, access_log=None, handler_cancellation=True)

#!/usr/bin/env python3
import json
import os
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse


def env(name, default=""):
    return os.environ.get(name, default)


def int_env(name, default):
    try:
        return int(env(name, str(default)))
    except ValueError:
        return default


def bool_env(name, default=False):
    value = env(name)
    if value is None or value == "":
        return default
    return value.strip().lower() in {"1", "true", "yes", "on"}


def csv_env(name, default):
    value = env(name)
    if value is None or value.strip() == "":
        return list(default)
    return [item.strip() for item in value.split(",") if item.strip()]


STATE_PATH = Path(env("MAGLEV_SERVICE_STATE_PATH", "/naim/private/discovery-state.json"))
TTL_SECONDS = int_env("MAGLEV_SERVICE_DISCOVERY_TTL_SECONDS", 120)
MAX_DISCOVERY_NODES = max(1, int_env("MAGLEV_SERVICE_MAX_DISCOVERY_NODES", 1024))
MAX_ADVERTISEMENT_BYTES = max(
    1024, int_env("MAGLEV_SERVICE_MAX_ADVERTISEMENT_BYTES", 64 * 1024)
)
MAX_REQUEST_BYTES = max(
    MAX_ADVERTISEMENT_BYTES,
    int_env("MAGLEV_SERVICE_MAX_REQUEST_BYTES", 1024 * 1024),
)
MAX_CONNECTIONS = max(1, int_env("MAGLEV_SERVICE_MAX_CONNECTIONS", 64))
REQUEST_TIMEOUT_SECONDS = max(
    1, int_env("MAGLEV_SERVICE_REQUEST_TIMEOUT_SECONDS", 15)
)
_state_lock = threading.Lock()


def now_ms():
    return int(time.time() * 1000)


def load_state():
    if not STATE_PATH.exists():
        return {"schema": "maglev.service.discovery.state.v1", "advertisements": []}
    try:
        with STATE_PATH.open("r", encoding="utf-8") as handle:
            payload = json.load(handle)
        if isinstance(payload, dict) and isinstance(payload.get("advertisements"), list):
            return payload
    except (OSError, json.JSONDecodeError):
        pass
    return {"schema": "maglev.service.discovery.state.v1", "advertisements": []}


def save_state(state):
    STATE_PATH.parent.mkdir(parents=True, exist_ok=True)
    tmp = STATE_PATH.with_suffix(".tmp")
    with tmp.open("w", encoding="utf-8") as handle:
        json.dump(state, handle, indent=2, sort_keys=True)
        handle.write("\n")
    tmp.replace(STATE_PATH)


def prune_advertisements(items):
    current = now_ms()
    pruned = []
    for item in items:
        if not isinstance(item, dict):
            continue
        expires_at = item.get("expiresAt")
        try:
            if expires_at and int(expires_at) < current:
                continue
        except (TypeError, ValueError):
            pass
        pruned.append(item)
    return pruned[-MAX_DISCOVERY_NODES:]


def advertisement_size(advertisement):
    return len(
        json.dumps(advertisement, separators=(",", ":"), sort_keys=True).encode(
            "utf-8"
        )
    )


class BoundedThreadingHTTPServer(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, server_address, request_handler_class):
        self._request_slots = threading.BoundedSemaphore(MAX_CONNECTIONS)
        super().__init__(server_address, request_handler_class)

    def get_request(self):
        request, client_address = super().get_request()
        request.settimeout(REQUEST_TIMEOUT_SECONDS)
        return request, client_address

    def process_request(self, request, client_address):
        if not self._request_slots.acquire(blocking=False):
            try:
                request.sendall(
                    b"HTTP/1.1 503 Service Unavailable\r\n"
                    b"Content-Length: 0\r\nConnection: close\r\n\r\n"
                )
            finally:
                self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self._request_slots.release()
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._request_slots.release()


MAX_OFFICE_CHAT_INTERVAL_SECONDS = 86400


def office_chat_interval_seconds():
    """Time between two emoji chats of the office agents, or None when the
    plane does not set it (the Maglev setting then applies). 0 stops them."""
    value = env("MAGLEV_SERVICE_OFFICE_CHAT_INTERVAL_SECONDS").strip()
    if not value:
        return None
    try:
        seconds = int(value)
    except ValueError:
        return None
    if seconds < 0 or seconds > MAX_OFFICE_CHAT_INTERVAL_SECONDS:
        return None
    return seconds


def discovery_payload():
    base_url = env("MAGLEV_SERVICE_PUBLIC_BASE_URL")
    return {
        "schema": env("MAGLEV_SERVICE_SCHEMA", "maglev.service.discovery.v1"),
        "plane": env("MAGLEV_SERVICE_PLANE_NAME"),
        "model": {
            "openaiBaseUrl": env("MAGLEV_SERVICE_MODEL_BASE_URL"),
            "servedModelName": env("MAGLEV_SERVICE_SERVED_MODEL_NAME"),
            "contextWindow": int_env("MAGLEV_SERVICE_CONTEXT_WINDOW", 0),
            "modelFamily": env("MAGLEV_SERVICE_MODEL_FAMILY"),
            "runtimeProfile": env("MAGLEV_SERVICE_RUNTIME_PROFILE"),
            "languageModelOnly": bool_env("MAGLEV_SERVICE_LANGUAGE_MODEL_ONLY", False),
            "reasoningParser": env("MAGLEV_SERVICE_REASONING_PARSER"),
            "toolCallParser": env("MAGLEV_SERVICE_TOOL_CALL_PARSER"),
            "toolAutoChoice": bool_env("MAGLEV_SERVICE_TOOL_AUTO_CHOICE", False),
            "modalities": csv_env("MAGLEV_SERVICE_MODALITIES", ["text"]),
            "activeModalities": csv_env("MAGLEV_SERVICE_ACTIVE_MODALITIES", ["text"]),
            "visionAvailable": bool_env("MAGLEV_SERVICE_VISION_AVAILABLE", False),
            "visionEnabled": bool_env("MAGLEV_SERVICE_VISION_ENABLED", False),
            "imagePayloadLimitBytes": int_env("MAGLEV_SERVICE_IMAGE_PAYLOAD_LIMIT_BYTES", 0),
            "videoPayloadLimitBytes": int_env("MAGLEV_SERVICE_VIDEO_PAYLOAD_LIMIT_BYTES", 0),
            "visualContextWindow": int_env("MAGLEV_SERVICE_VISUAL_CONTEXT_WINDOW", 0),
        },
        "capabilities": {
            "voiceListenerUrl": env("NAIM_VOICE_LISTENER_BASE"),
            "voiceMakerUrl": env("NAIM_VOICE_MAKER_BASE"),
        },
        "office": {
            "chatIntervalSeconds": office_chat_interval_seconds(),
        },
        "discovery": {
            "announceUrl": join_url(base_url, "/v1/discovery/announce"),
            "nodesUrl": join_url(base_url, "/v1/discovery/nodes"),
            "ttlSeconds": TTL_SECONDS,
        },
    }


def join_url(base, path):
    if not base:
        return path
    return base.rstrip("/") + path


class Handler(BaseHTTPRequestHandler):
    server_version = "MaglevService/1.0"

    def log_message(self, fmt, *args):
        return

    def send_json(self, status, payload):
        body = json.dumps(payload, sort_keys=True).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def read_json(self):
        try:
            length = int(self.headers.get("Content-Length", "0") or "0")
        except ValueError:
            return None
        if length <= 0 or length > MAX_REQUEST_BYTES:
            return None
        try:
            return json.loads(self.rfile.read(length).decode("utf-8"))
        except (OSError, UnicodeDecodeError, json.JSONDecodeError):
            return None

    def do_GET(self):
        path = urlparse(self.path).path
        if path == "/health":
            self.send_json(200, {"status": "ok", "service": "maglev-service"})
            return
        if path == "/.well-known/maglev-service.json":
            self.send_json(200, discovery_payload())
            return
        if path == "/v1/discovery/model":
            self.send_json(200, discovery_payload()["model"])
            return
        if path == "/v1/discovery/capabilities":
            self.send_json(200, discovery_payload()["capabilities"])
            return
        if path == "/v1/discovery/nodes":
            with _state_lock:
                state = load_state()
                advertisements = prune_advertisements(state.get("advertisements", []))
                if advertisements != state.get("advertisements", []):
                    state["advertisements"] = advertisements
                    save_state(state)
            self.send_json(200, {"schema": "maglev.discovery.nodes.v1", "devices": advertisements})
            return
        self.send_json(404, {"status": "not_found"})

    def do_POST(self):
        path = urlparse(self.path).path
        if path != "/v1/discovery/announce":
            self.send_json(404, {"status": "not_found"})
            return
        payload = self.read_json()
        advertisement = payload.get("advertisement") if isinstance(payload, dict) else None
        if not isinstance(advertisement, dict):
            self.send_json(400, {"status": "bad_request", "message": "advertisement object is required"})
            return
        if advertisement.get("schema") != "maglev.node.advertisement.v1":
            self.send_json(400, {"status": "bad_request", "message": "unsupported advertisement schema"})
            return
        if not advertisement.get("deviceId") or not advertisement.get("publicKey"):
            self.send_json(400, {"status": "bad_request", "message": "deviceId and publicKey are required"})
            return
        if advertisement_size(advertisement) > MAX_ADVERTISEMENT_BYTES:
            self.send_json(
                413,
                {"status": "request_too_large", "message": "advertisement is too large"},
            )
            return
        with _state_lock:
            state = load_state()
            active = prune_advertisements(state.get("advertisements", []))
            existing = any(
                item.get("deviceId") == advertisement.get("deviceId")
                for item in active
            )
            if not existing and len(active) >= MAX_DISCOVERY_NODES:
                self.send_json(
                    429,
                    {"status": "capacity_reached", "message": "discovery node limit reached"},
                )
                return
            advertisements = [
                item
                for item in active
                if item.get("deviceId") != advertisement.get("deviceId")
            ]
            advertisements.append(advertisement)
            state["advertisements"] = advertisements
            save_state(state)
        self.send_json(200, {"status": "ok", "deviceId": advertisement.get("deviceId"), "ttlSeconds": TTL_SECONDS})


def main():
    host = env("HOST", "0.0.0.0")
    port = int_env("PORT", 18160)
    BoundedThreadingHTTPServer((host, port), Handler).serve_forever()


if __name__ == "__main__":
    main()

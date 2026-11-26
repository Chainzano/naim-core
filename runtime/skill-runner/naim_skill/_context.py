"""The context object: the only way from a skill program to the outside."""

from __future__ import annotations

import base64
from datetime import datetime
from typing import Any, Protocol


class ContextError(Exception):
    """A context operation failed, for example a file was not found."""


class Channel(Protocol):
    """Transport of context operations. The executor and tests provide it."""

    def call(self, op: str, args: dict[str, Any]) -> Any:
        """Do one operation. Raise ContextError when the operation fails."""

    def progress(self, stage: str, percent: int | None) -> None:
        """Report one work stage."""

    def log(self, message: str) -> None:
        """Write one short technical message to the call log."""

    def evidence(self) -> list[dict[str, Any]]:
        """Return the receipts of the operations done so far."""


def _text(name: str, value: object) -> str:
    if not isinstance(value, str):
        raise TypeError(f"{name} must be text")
    return value


class Files:
    """Files that the user gave to this call through a grant."""

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def list(self, grant_id: str, path: str = "") -> list[dict[str, Any]]:
        return self._channel.call("files.list", {
            "grantId": _text("grant_id", grant_id), "path": _text("path", path)})

    def read_text(self, grant_id: str, path: str,
                  encoding: str = "utf-8") -> str:
        return self.read_bytes(grant_id, path).decode(encoding)

    def read_bytes(self, grant_id: str, path: str) -> bytes:
        value = self._channel.call("files.read_bytes", {
            "grantId": _text("grant_id", grant_id), "path": _text("path", path)})
        return base64.b64decode(_text("file data", value), validate=True)

    def write_text(self, grant_id: str, path: str, text: str,
                   encoding: str = "utf-8") -> dict[str, Any]:
        return self.write_bytes(grant_id, path,
                                _text("text", text).encode(encoding))

    def write_bytes(self, grant_id: str, path: str,
                    data: bytes) -> dict[str, Any]:
        if not isinstance(data, bytes):
            raise TypeError("data must be bytes")
        return self._channel.call("files.write_bytes", {
            "grantId": _text("grant_id", grant_id), "path": _text("path", path),
            "data": base64.b64encode(data).decode("ascii")})


class Knowledge:
    """The Knowledge Vault of the plane."""

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def search(self, query: str, limit: int = 10) -> list[dict[str, Any]]:
        return self._channel.call("knowledge.search", {
            "query": _text("query", query), "limit": int(limit)})

    def read(self, block_id: str) -> dict[str, Any]:
        return self._channel.call("knowledge.read", {
            "blockId": _text("block_id", block_id)})

    def put(self, key: str, value: dict[str, Any]) -> dict[str, Any]:
        if not isinstance(value, dict):
            raise TypeError("value must be a dictionary")
        return self._channel.call("knowledge.put", {
            "key": _text("key", key), "value": value})


class Http:
    """Web pages through the Secure Browsing policy of the plane."""

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def get(self, url: str) -> dict[str, Any]:
        return self._channel.call("http.get", {"url": _text("url", url)})


class Devices:
    """Commands to devices of the user."""

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def command(self, device_id: str, command: str,
                arguments: dict[str, Any] | None = None) -> dict[str, Any]:
        return self._channel.call("devices.command", {
            "deviceId": _text("device_id", device_id),
            "command": _text("command", command),
            "arguments": dict(arguments or {})})


class Ui:
    """Actions in the application of the client, for example DemoApp."""

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def action(self, name: str,
               arguments: dict[str, Any] | None = None) -> dict[str, Any]:
        return self._channel.call("ui.action", {
            "name": _text("name", name), "arguments": dict(arguments or {})})


class Context:
    """Capabilities of one skill call.

    Each operation goes to the executor. The executor checks the declared
    effects, writes the call journal and keeps the receipts.
    """

    def __init__(self, channel: Channel) -> None:
        self._channel = channel
        self.files = Files(channel)
        self.knowledge = Knowledge(channel)
        self.http = Http(channel)
        self.devices = Devices(channel)
        self.ui = Ui(channel)

    def now(self) -> datetime:
        """Return the current time in UTC. The value goes to the journal."""
        return datetime.fromisoformat(
            _text("time", self._channel.call("clock.now", {})))

    def random(self) -> float:
        """Return a random number in [0, 1). The value goes to the journal."""
        value = self._channel.call("random.float", {})
        if not isinstance(value, float) or not 0.0 <= value < 1.0:
            raise ContextError("The executor returned an invalid random value")
        return value

    def progress(self, stage: str, percent: int | None = None) -> None:
        """Report one work stage to the status line of the client."""
        if percent is not None:
            percent = max(0, min(100, int(percent)))
        self._channel.progress(_text("stage", stage)[:200], percent)

    def log(self, message: str) -> None:
        """Write one short technical message to the call log."""
        self._channel.log(_text("message", message)[:1000])

    def evidence(self) -> list[dict[str, Any]]:
        """Return the receipts of the operations done so far."""
        return self._channel.evidence()

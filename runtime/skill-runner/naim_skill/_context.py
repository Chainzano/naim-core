"""The context object: the only way from a skill program to the outside."""

from __future__ import annotations

import base64
from datetime import datetime
from typing import Any, Protocol

from ._operations import MAX_READ_BYTES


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

    def read_bytes(self, grant_id: str, path: str, offset: int = 0,
                   length: int | None = None) -> bytes:
        """Read a file, or `length` bytes from `offset`.

        One operation returns at most 2 MiB. Without `length` the method
        reads the whole file in parts of 2 MiB; each part is one operation.
        """
        if length is not None:
            return self._read_part(grant_id, path, offset, length)
        data = bytearray()
        while True:
            part = self._read_part(grant_id, path, offset + len(data),
                                   MAX_READ_BYTES)
            data += part
            if len(part) < MAX_READ_BYTES:
                return bytes(data)

    def _read_part(self, grant_id: str, path: str, offset: int,
                   length: int) -> bytes:
        for name, value, low in (("offset", offset, 0), ("length", length, 1)):
            if isinstance(value, bool) or not isinstance(value, int) \
                    or value < low:
                raise TypeError(f"{name} must be an integer of at least {low}")
        if length > MAX_READ_BYTES:
            raise ValueError(f"length must be at most {MAX_READ_BYTES}")
        value = self._channel.call("files.read_bytes", {
            "grantId": _text("grant_id", grant_id), "path": _text("path", path),
            "offset": offset, "length": length})
        data = base64.b64decode(_text("file data", value), validate=True)
        if len(data) > length:
            raise ContextError("The client returned more bytes than asked")
        return data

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
    """The Knowledge Vault of the plane.

    `search` and `read` see the knowledge of the plane in the scope of the
    request owner. `put`, `get` and `delete` keep the data of the skill: one
    value per key, visible only to the same owner in the same plane. All
    versions and child skills of one root skill share the keys.
    """

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def search(self, query: str, limit: int = 10) -> list[dict[str, Any]]:
        return self._channel.call("knowledge.search", {
            "query": _text("query", query), "limit": int(limit)})

    def read(self, block_id: str) -> dict[str, Any]:
        return self._channel.call("knowledge.read", {
            "blockId": _text("block_id", block_id)})

    def put(self, key: str, value: Any, *, title: str | None = None,
            expires_in_seconds: int | None = None,
            expected_version_id: str | None = None) -> dict[str, Any]:
        """Write the JSON value of a key.

        Return `{"blockId", "versionId", "created"}`. With
        `expected_version_id` the write happens only when the key has this
        version ("" : only when the key is absent).
        """
        args: dict[str, Any] = {"key": _text("key", key), "value": value}
        if title is not None:
            args["title"] = _text("title", title)
        if expires_in_seconds is not None:
            if isinstance(expires_in_seconds, bool) \
                    or not isinstance(expires_in_seconds, int):
                raise TypeError("expires_in_seconds must be an integer")
            args["expiresInSeconds"] = expires_in_seconds
        if expected_version_id is not None:
            args["expectedVersionId"] = _text("expected_version_id",
                                              expected_version_id)
        return self._channel.call("knowledge.put", args)

    def get(self, key: str) -> dict[str, Any] | None:
        """Return `{"blockId", "versionId", "value", "title", "updatedAt"}`,
        or None when the key is absent or expired."""
        return self._channel.call("knowledge.get", {"key": _text("key", key)})

    def delete(self, key: str) -> dict[str, Any]:
        """Delete a key. Return `{"deleted": bool}`."""
        return self._channel.call("knowledge.delete",
                                  {"key": _text("key", key)})


class Http:
    """Web pages through the Secure Browsing policy of the plane."""

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def get(self, url: str) -> dict[str, Any]:
        return self._channel.call("http.get", {"url": _text("url", url)})


class Service:
    """Read-only HTTP services that the operator set for the plane.

    The controller sends the request with the credential of the service; the
    program never sees it. The answer is the JSON body of the service.
    """

    def __init__(self, channel: Channel) -> None:
        self._channel = channel

    def get(self, name: str, path: str,
            params: dict[str, str] | None = None) -> Any:
        values = dict(params or {})
        for key, value in values.items():
            _text("params key", key)
            _text(f"params[{key}]", value)
        return self._channel.call("service.get", {
            "service": _text("name", name), "path": _text("path", path),
            "params": values})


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
        self.service = Service(channel)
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

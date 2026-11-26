"""Test context for the tests of a program skill.

Skill tests run in the sandbox without real files, devices or networks.
`FakeContext` answers every context operation from test data in memory and
fails when the skill uses an effect that it did not declare.
"""

from __future__ import annotations

import base64
import json
from collections.abc import Callable, Iterable, Mapping
from datetime import datetime, timezone
from typing import Any

from ._context import Context, ContextError
from ._operations import operation


class UndeclaredEffectError(AssertionError):
    """The skill used an effect that its class does not declare."""


class FakeChannel:
    """Answers context operations from test data."""

    def __init__(
        self,
        *,
        effects: Iterable[str] | None = None,
        files: Mapping[str, Mapping[str, bytes | str]] | None = None,
        knowledge: Iterable[Mapping[str, Any]] = (),
        http: Mapping[str, Mapping[str, Any]] | None = None,
        devices: Callable[[str, str, dict[str, Any]], dict[str, Any]] | None = None,
        ui: Callable[[str, dict[str, Any]], dict[str, Any]] | None = None,
        now: datetime | None = None,
        random_values: Iterable[float] = (),
    ) -> None:
        self.effects = None if effects is None else frozenset(effects)
        self.files = {grant: {path: content.encode("utf-8")
                              if isinstance(content, str) else bytes(content)
                              for path, content in entries.items()}
                      for grant, entries in (files or {}).items()}
        self.knowledge = {str(block["id"]): dict(block) for block in knowledge}
        self.http = dict(http or {})
        self.devices = devices
        self.ui = ui
        self.now = now or datetime(2026, 1, 1, tzinfo=timezone.utc)
        self.random_values = list(random_values)
        self.calls: list[tuple[str, dict[str, Any]]] = []
        self.progress_events: list[tuple[str, int | None]] = []
        self.log_messages: list[str] = []
        self.receipts: list[dict[str, Any]] = []

    def call(self, op: str, args: dict[str, Any]) -> Any:
        effect = operation(op).effect
        if (self.effects is not None and effect != "none"
                and effect not in self.effects):
            raise UndeclaredEffectError(
                f"{op} needs the effect '{effect}', which is not declared")
        self.calls.append((op, json.loads(json.dumps(args))))
        value = getattr(self, "_" + op.replace(".", "_"))(**args)
        self.receipts.append({"op": op, "test": True})
        return value

    def progress(self, stage: str, percent: int | None) -> None:
        self.progress_events.append((stage, percent))

    def log(self, message: str) -> None:
        self.log_messages.append(message)

    def evidence(self) -> list[dict[str, Any]]:
        return list(self.receipts)

    def _grant(self, grant_id: str) -> dict[str, bytes]:
        if grant_id not in self.files:
            raise ContextError(f"No access grant {grant_id}")
        return self.files[grant_id]

    def _files_list(self, grantId: str, path: str) -> list[dict[str, Any]]:
        prefix = path.rstrip("/") + "/" if path else ""
        return [{"path": name, "size": len(data)}
                for name, data in sorted(self._grant(grantId).items())
                if name.startswith(prefix)]

    def _files_read_bytes(self, grantId: str, path: str) -> str:
        entries = self._grant(grantId)
        if path not in entries:
            raise ContextError(f"File not found: {path}")
        return base64.b64encode(entries[path]).decode("ascii")

    def _files_write_bytes(self, grantId: str, path: str,
                           data: str) -> dict[str, Any]:
        content = base64.b64decode(data, validate=True)
        self._grant(grantId)[path] = content
        return {"path": path, "size": len(content)}

    def _knowledge_search(self, query: str, limit: int) -> list[dict[str, Any]]:
        words = query.casefold()
        found = [block for block in self.knowledge.values()
                 if words in json.dumps(block, ensure_ascii=False).casefold()]
        return found[:limit]

    def _knowledge_read(self, blockId: str) -> dict[str, Any]:
        if blockId not in self.knowledge:
            raise ContextError(f"Knowledge block not found: {blockId}")
        return self.knowledge[blockId]

    def _knowledge_put(self, key: str, value: dict[str, Any]) -> dict[str, Any]:
        self.knowledge[key] = {"id": key, **value}
        return {"id": key}

    def _http_get(self, url: str) -> dict[str, Any]:
        if url not in self.http:
            raise ContextError(f"No test page for {url}")
        return dict(self.http[url])

    def _devices_command(self, deviceId: str, command: str,
                         arguments: dict[str, Any]) -> dict[str, Any]:
        if self.devices is None:
            raise ContextError("No test device")
        return self.devices(deviceId, command, arguments)

    def _ui_action(self, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
        if self.ui is None:
            raise ContextError("No test application")
        return self.ui(name, arguments)

    def _clock_now(self) -> str:
        return self.now.isoformat()

    def _random_float(self) -> float:
        if not self.random_values:
            raise ContextError("No test random values")
        return float(self.random_values.pop(0))


class FakeContext(Context):
    """Context for skill tests. `channel` keeps the calls and the writes."""

    def __init__(self, **test_data: Any) -> None:
        self.channel = FakeChannel(**test_data)
        super().__init__(self.channel)


def context_for(skill: type, **test_data: Any) -> FakeContext:
    """Return a test context that allows only the effects of `skill`."""
    return FakeContext(effects=skill.effects, **test_data)

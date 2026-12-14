"""Test context for the tests of a program skill.

Skill tests run in the sandbox without real files, devices or networks.
`FakeContext` answers every context operation from test data in memory and
fails when the skill uses an effect that it did not declare. The keys of
`ctx.knowledge.put` live in `channel.data` with the limits of the plane.
"""

from __future__ import annotations

import base64
import json
from collections.abc import Callable, Iterable, Mapping
from datetime import datetime, timedelta, timezone
from typing import Any

from ._context import Context, ContextError
from ._egress import EgressTemplate, declared
from ._operations import operation

# The limits of the skill data of the plane (controller plane tools).
MAX_KEY_BYTES = 128
MAX_VALUE_BYTES = 64 * 1024
MAX_TITLE_CHARS = 200
MIN_EXPIRY_SECONDS = 60
MAX_EXPIRY_SECONDS = 365 * 24 * 3600
MAX_KEYS = 1000


class UndeclaredEffectError(AssertionError):
    """The skill used an effect that its class does not declare."""


# The fields of a ctx.http.get result (controller http.get). A test page sets
# some of them; "error" makes the read fail as a failed live read does. Other
# fields, for example status_code, do not exist live.
HTTP_PAGE_FIELDS = frozenset({"url", "finalUrl", "contentType", "title", "text", "truncated"})
MAX_HTTP_TEXT_BYTES = 256 * 1024


class FakeChannel:
    """Answers context operations from test data."""

    def __init__(
        self,
        *,
        effects: Iterable[str] | None = None,
        files: Mapping[str, Mapping[str, bytes | str]] | None = None,
        knowledge: Iterable[Mapping[str, Any]] = (),
        http: Mapping[str, Mapping[str, Any]] | None = None,
        services: Mapping[str, Callable[[str, dict[str, str]], Any]] | None = None,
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
        # Skill data: key -> {"value", "title", "versionId", "updatedAt",
        # "expiresAt"}.
        self.data: dict[str, dict[str, Any]] = {}
        self._versions = 0
        self.http = dict(http or {})
        # Service name -> handler(path, params) that returns the JSON body.
        self.services = dict(services or {})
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

    def _files_read_bytes(self, grantId: str, path: str, offset: int,
                          length: int) -> str:
        entries = self._grant(grantId)
        if path not in entries:
            raise ContextError(f"File not found: {path}")
        return base64.b64encode(
            entries[path][offset:offset + length]).decode("ascii")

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

    def _live(self, key: str) -> dict[str, Any] | None:
        if not key or len(key.encode("utf-8")) > MAX_KEY_BYTES or any(
                ord(char) < 0x20 or ord(char) == 0x7f for char in key):
            raise ContextError("invalid_key")
        entry = self.data.get(key)
        if entry is not None and entry["expiresAt"] is not None \
                and entry["expiresAt"] <= self.now:
            del self.data[key]
            entry = None
        return entry

    def _knowledge_put(self, key: str, value: Any, title: str | None = None,
                       expiresInSeconds: int | None = None,
                       expectedVersionId: str | None = None) -> dict[str, Any]:
        entry = self._live(key)
        if len(json.dumps(value, ensure_ascii=False, separators=(",", ":"))
               .encode("utf-8")) > MAX_VALUE_BYTES:
            raise ContextError("value_too_large")
        if title is not None and not 0 < len(title) <= MAX_TITLE_CHARS:
            raise ContextError("invalid_arguments")
        if expiresInSeconds is not None and not (
                MIN_EXPIRY_SECONDS <= expiresInSeconds <= MAX_EXPIRY_SECONDS):
            raise ContextError("invalid_arguments")
        current = entry["versionId"] if entry else ""
        if expectedVersionId is not None and expectedVersionId != current:
            raise ContextError("version_conflict")
        if entry is None and sum(
                1 for name in list(self.data) if self._live(name)) >= MAX_KEYS:
            raise ContextError("quota_exceeded")
        self._versions += 1
        self.data[key] = {
            "value": json.loads(json.dumps(value)), "title": title or key,
            "versionId": f"v{self._versions}",
            "updatedAt": self.now.isoformat(),
            "expiresAt": None if expiresInSeconds is None
            else self.now + timedelta(seconds=expiresInSeconds)}
        return {"blockId": f"skill-data-test-{key}",
                "versionId": self.data[key]["versionId"],
                "created": entry is None}

    def _knowledge_get(self, key: str) -> dict[str, Any] | None:
        entry = self._live(key)
        if entry is None:
            return None
        return {"blockId": f"skill-data-test-{key}",
                "versionId": entry["versionId"],
                "value": json.loads(json.dumps(entry["value"])),
                "title": entry["title"], "updatedAt": entry["updatedAt"]}

    def _knowledge_delete(self, key: str) -> dict[str, Any]:
        return {"deleted": self._live(key) is not None
                and self.data.pop(key, None) is not None}

    def _http_get(self, url: str) -> dict[str, Any]:
        if _EGRESS is not None and not declared(url, _EGRESS):
            raise ContextError(f"egress_not_declared: {url} matches no egress template")
        if url not in self.http:
            raise ContextError(f"No test page for {url}")
        page = dict(self.http[url])
        if "error" in page:
            if set(page) != {"error"} or not isinstance(page["error"], str):
                raise AssertionError(f"Test page {url}: an error page is {{'error': '<code>'}}")
            raise ContextError(page["error"])
        unknown = sorted(set(page) - HTTP_PAGE_FIELDS)
        if unknown:
            raise AssertionError(
                f"Test page {url} has fields that ctx.http.get does not return: {unknown}. "
                f"A result has only {sorted(HTTP_PAGE_FIELDS)}; a failed read raises "
                "ContextError (test page {'error': 'fetch_failed'}).")
        text = page.get("text", "")
        if not isinstance(text, str):
            raise AssertionError(f"Test page {url}: text is a string")
        data = text.encode("utf-8")
        cut = data[:MAX_HTTP_TEXT_BYTES].decode("utf-8", "ignore")
        return {"url": page.get("url", url), "finalUrl": page.get("finalUrl", url),
                "contentType": page.get("contentType", "text/html"),
                "title": page.get("title"), "text": cut,
                "truncated": len(data) > MAX_HTTP_TEXT_BYTES}

    def _service_get(self, service: str, path: str,
                     params: dict[str, str]) -> Any:
        if service not in self.services:
            raise ContextError(f"No test service {service}")
        return json.loads(json.dumps(self.services[service](path, dict(params))))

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


# The egress templates of the tested version; None outside a review run.
_EGRESS: list[EgressTemplate] | None = None


def declare_egress(templates: list[dict[str, Any]]) -> None:
    """Answer test pages only for URLs that match these templates."""
    global _EGRESS
    _EGRESS = [EgressTemplate(template) for template in templates]


class FakeContext(Context):
    """Context for skill tests. `channel` keeps the calls and the writes."""

    def __init__(self, **test_data: Any) -> None:
        self.channel = FakeChannel(**test_data)
        super().__init__(self.channel)


def context_for(skill: type, **test_data: Any) -> FakeContext:
    """Return a test context that allows only the effects of `skill`."""
    return FakeContext(effects=skill.effects, **test_data)

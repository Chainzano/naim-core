"""Sends route steps and records what a client can see of each answer."""

from datetime import datetime, timezone
import json
from pathlib import Path
import re


class RouteRecorder:
    # Values that change between two runs.
    _VOLATILE = (
        (re.compile(r"\b\d{4}-\d\d-\d\d[T ]\d\d:\d\d:\d\d(\.\d+)?Z?"), "<time>"),
        (re.compile(r"\b[0-9a-f]{32,}\b"), "<hex>"),
        (re.compile(r"127\.0\.0\.1:\d+"), "127.0.0.1:<port>"),
        (re.compile(r"\b(\w+-)\d{13,}[-\w]*"), r"\1<id>"),
    )

    # Fields with a decision of the controller: the record has the value.
    _DECISIONS = ("changed", "isError", "restart_required", "status_code", "valid")
    # A document with thousands of fields: its own test checks it.
    _DOCUMENTS = ("schema",)

    def __init__(self, controller):
        self.controller = controller
        self.values = {"now": datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%S"),
                       "repo": str(Path(__file__).resolve().parents[2])}

    def run(self, steps):
        return [self._record(step) for step in steps]

    def _record(self, step):
        path = self._expand(step.path)
        body = step.body if isinstance(step.body, str) else json.dumps(step.body)
        record = {"step": step.name, "caller": step.caller or "anonymous",
                  "request": step.method + " " + step.path}
        try:
            status, kind, data = self.controller.request(
                self._expand(step.caller), step.method, path, self._expand(body),
                step.headers, step.stream)
        except OSError as error:
            if self.controller.process.poll() is not None:
                raise RuntimeError("the controller stopped at " + str(record)) from error
            raise RuntimeError("no answer to " + str(record)) from error
        record["status"] = status
        try:
            answer = json.loads(data)
        except ValueError:
            record["type"] = kind
            if kind == "text/event-stream":
                record["frames"] = [line for line in data.decode().splitlines()
                                    if line.startswith((":", "event:"))]
            return record
        for name, place in step.capture.items():
            value = answer
            for key in place.split("/"):
                value = value[int(key) if isinstance(value, list) else key]
            self.values[name] = str(value)
        record["shape"] = self._shape(answer)
        refusal = answer if status >= 400 else self._mcp_refusal(answer)
        if isinstance(refusal, dict):
            record["error"] = {key: self._normalize(refusal[key])
                               for key in ("status", "code", "message", "error")
                               if key in refusal}
        return record

    @staticmethod
    def _mcp_refusal(answer):
        """MCP sends the refusal of a tool call with the HTTP status 200."""
        if not isinstance(answer, dict) or "jsonrpc" not in answer:
            return None
        result = answer.get("result", {})
        if not result.get("isError"):
            return answer if "error" in answer else None
        refusal = result.get("structuredContent")
        if refusal is None:
            return {"message": result["content"][0]["text"]}
        # The record has the inner status code of a module that answered.
        return refusal if "code" in refusal else None

    def _expand(self, text):
        return re.sub(r"\{([a-z_]+)\}",
                      lambda found: self.values.get(found[1], found[0]), text)

    def _normalize(self, value):
        if isinstance(value, dict):
            return {key: self._normalize(item) for key, item in value.items()}
        if isinstance(value, list):
            return [self._normalize(item) for item in value]
        if not isinstance(value, str):
            return value
        value = value.replace(str(self.controller.work), "<work>")
        value = value.replace(self.values["repo"], "<repo>")
        for pattern, replacement in self._VOLATILE:
            value = pattern.sub(replacement, value)
        return value

    def _field(self, key, value):
        if key in self._DOCUMENTS and isinstance(value, dict):
            return "document"
        return value if key in self._DECISIONS else self._shape(value)

    def _shape(self, value):
        if isinstance(value, dict):
            return {self._normalize(key): self._field(key, value[key]) for key in sorted(value)}
        if isinstance(value, list):
            return [self._shape(value[0])] if value else []
        if isinstance(value, bool):
            return "boolean"
        if isinstance(value, (int, float)):
            return "number"
        return "null" if value is None else "string"

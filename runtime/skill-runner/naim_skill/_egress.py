"""The declared public reads of a program skill (`egress` of its version).

Skill tests answer `ctx.http.get` only for a URL that matches one declared
template. The outbound broker applies the same rule to each real read: the
same scheme, host, path and query keys, with values only in the declared
places and inside the declared limits.
"""

from __future__ import annotations

import re
import unicodedata
from typing import Any
from urllib.parse import parse_qsl, quote, unquote, urlsplit

ARGUMENT = re.compile(r"\{([a-z][a-z0-9_]{0,31})\}")
VALUE_PUNCTUATION = set(" -.,'")


class EgressTemplate:
    """One declared public GET: https URL text with {argument} places."""

    def __init__(self, value: Any) -> None:
        if (not isinstance(value, dict) or set(value) != {"method", "url", "args"}
                or value["method"] != "GET" or not isinstance(value["url"], str)
                or not isinstance(value["args"], dict)):
            raise ValueError("invalid egress template")
        parsed = urlsplit(value["url"])
        if (parsed.scheme != "https" or parsed.fragment or parsed.port is not None
                or "@" in parsed.netloc or not parsed.hostname):
            raise ValueError("invalid egress template")
        self.host = parsed.hostname
        self.path = [self._part(segment) for segment in parsed.path.split("/")]
        self.query: dict[str, tuple[str, str]] = {}
        for key, item in parse_qsl(parsed.query, keep_blank_values=True):
            self.query[key] = self._part(item)
        self.args = {name: int(limit["maxChars"])
                     for name, limit in value["args"].items()}

    @staticmethod
    def _part(text: str) -> tuple[str, str]:
        whole = ARGUMENT.fullmatch(text)
        return ("arg", whole.group(1)) if whole else ("text", text)

    def _value(self, name: str, encoded: str, *, query: bool) -> bool:
        value = unquote(encoded.replace("+", " ") if query else encoded,
                        errors="strict")
        if not 1 <= len(value) <= self.args.get(name, 0) or value != value.strip():
            return False
        # "." and ".." would move a path to another place of the host.
        if not value.strip("."):
            return False
        if any(char not in VALUE_PUNCTUATION
               and unicodedata.category(char)[0] not in {"L", "N"}
               for char in value):
            return False
        plain = quote(value, safe="")
        return encoded in {plain, plain.replace("%20", "+")} if query else encoded == plain

    def matches(self, url: str) -> bool:
        try:
            parsed = urlsplit(url)
            if (parsed.scheme != "https" or parsed.hostname != self.host
                    or parsed.port is not None or parsed.username is not None
                    or parsed.fragment or parsed.netloc != self.host):
                return False
            segments = parsed.path.split("/")
            if len(segments) != len(self.path):
                return False
            for (kind, expected), actual in zip(self.path, segments):
                if kind == "text" and actual != expected:
                    return False
                if kind == "arg" and not self._value(expected, actual, query=False):
                    return False
            pairs = ([item.split("=", 1) for item in parsed.query.split("&")]
                     if parsed.query else [])
            if any(len(pair) != 2 for pair in pairs):
                return False
            keys = [unquote(key) for key, _ in pairs]
            if len(set(keys)) != len(keys) or set(keys) != set(self.query):
                return False
            for key, encoded in pairs:
                kind, expected = self.query[unquote(key)]
                if kind == "text" and unquote(encoded.replace("+", " ")) != expected:
                    return False
                if kind == "arg" and not self._value(expected, encoded, query=True):
                    return False
        except (ValueError, UnicodeError):
            return False
        return True


def declared(url: str, templates: list[EgressTemplate]) -> bool:
    """True when `url` matches one declared template."""
    return any(template.matches(url) for template in templates)

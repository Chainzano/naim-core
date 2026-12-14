"""Skill egress grants: one device-signed release per program skill package.

The owner approves a grant once, when a skill package declares its public
reads. The grant names the skill, the exact package hash and a short list of
URL templates. A later read is allowed only when its URL matches one template
exactly: the same scheme, host, path and query keys, with model values only
in the declared argument places and inside the declared limits.
"""

from __future__ import annotations

import re
import unicodedata
from urllib.parse import parse_qsl, quote, unquote, urlsplit

from policy import Denied, public_url

GRANT_KIND = "skill.egress_grant"
MAX_TEMPLATES = 4
MAX_GRANT_SECONDS = 366 * 24 * 3600
MAX_RATE_PER_HOUR = 240
SKILL_ID = re.compile(r"[a-z][a-z0-9-]{0,63}")
ARGUMENT = re.compile(r"\{([a-z][a-z0-9_]{0,31})\}")
# Model values may contain letters, digits, spaces and few punctuation marks.
# No slash, question mark, ampersand, equals sign, percent sign or control
# character can reach the URL from a value.
VALUE_PUNCTUATION = set(" -.,'")


class SkillEgressTemplate:
    """One declared public GET: https URL text with {argument} places."""

    def __init__(self, value: object):
        if (not isinstance(value, dict) or set(value) != {"method", "url", "args"} or
                value["method"] != "GET" or not isinstance(value["url"], str) or
                not 1 <= len(value["url"]) <= 1024 or not isinstance(value["args"], dict) or
                not 1 <= len(value["args"]) <= 8):
            raise Denied("invalid_egress_template")
        text = value["url"]
        try:
            parsed = urlsplit(text)
        except ValueError as failure:
            raise Denied("invalid_egress_template") from failure
        if (parsed.scheme != "https" or parsed.fragment or "{" in parsed.netloc or
                "}" in parsed.netloc or parsed.port is not None or "@" in parsed.netloc):
            raise Denied("invalid_egress_template")
        # The host must be a public name. The places are replaced by a plain
        # word only for this check.
        public_url(ARGUMENT.sub("x", text))
        self.host = parsed.hostname
        self.path = [self._part(segment) for segment in parsed.path.split("/")]
        try:
            pairs = parse_qsl(parsed.query, keep_blank_values=True, strict_parsing=bool(parsed.query))
        except ValueError as failure:
            raise Denied("invalid_egress_template") from failure
        self.query = {}
        for key, item in pairs:
            if key in self.query or ARGUMENT.search(key):
                raise Denied("invalid_egress_template")
            self.query[key] = self._part(item)
        used = [part[1] for part in [*self.path, *self.query.values()] if part[0] == "arg"]
        self.args = {}
        for name, limit in value["args"].items():
            if (not isinstance(name, str) or not ARGUMENT.fullmatch("{" + name + "}") or
                    not isinstance(limit, dict) or set(limit) != {"maxChars"} or
                    type(limit["maxChars"]) is not int or not 1 <= limit["maxChars"] <= 200):
                raise Denied("invalid_egress_template")
            self.args[name] = limit["maxChars"]
        if sorted(used) != sorted(self.args) or len(set(used)) != len(used):
            raise Denied("invalid_egress_template")

    @staticmethod
    def _part(text: str) -> tuple[str, str]:
        whole = ARGUMENT.fullmatch(text)
        if whole:
            return ("arg", whole.group(1))
        if "{" in text or "}" in text:
            raise Denied("invalid_egress_template")
        return ("text", text)

    def _value(self, name: str, encoded: str, *, query: bool) -> None:
        value = unquote(encoded.replace("+", " ") if query else encoded, errors="strict")
        if not 1 <= len(value) <= self.args[name] or value != value.strip():
            raise Denied("egress_argument_rejected")
        # "." and ".." would move a path to another place of the host.
        if not value.strip("."):
            raise Denied("egress_argument_rejected")
        for char in value:
            if char in VALUE_PUNCTUATION:
                continue
            if unicodedata.category(char)[0] not in {"L", "N"}:
                raise Denied("egress_argument_rejected")
        # One canonical encoding: no other spelling of the same value.
        expected = quote(value, safe="") if not query else quote(value, safe="").replace("%20", "+")
        if encoded != expected and encoded != quote(value, safe=""):
            raise Denied("egress_argument_rejected")

    def matches(self, url: str) -> bool:
        try:
            parsed = urlsplit(url)
            host = parsed.hostname
            port = parsed.port
        except ValueError:
            return False
        if (parsed.scheme != "https" or host != self.host or port is not None or
                parsed.username is not None or parsed.fragment or
                parsed.netloc != self.host):
            return False
        segments = parsed.path.split("/")
        if len(segments) != len(self.path):
            return False
        try:
            for (kind, expected), actual in zip(self.path, segments):
                if kind == "text" and actual != expected:
                    return False
                if kind == "arg":
                    self._value(expected, actual, query=False)
            raw_pairs = [item.split("=", 1) for item in parsed.query.split("&")] if parsed.query else []
            if any(len(pair) != 2 for pair in raw_pairs):
                return False
            keys = [unquote(key) for key, _ in raw_pairs]
            if len(set(keys)) != len(keys) or set(keys) != set(self.query):
                return False
            for (key, encoded) in raw_pairs:
                kind, expected = self.query[unquote(key)]
                if kind == "text" and unquote(encoded.replace("+", " ")) != expected:
                    return False
                if kind == "arg":
                    self._value(expected, encoded, query=True)
        except (Denied, UnicodeError):
            return False
        return True


def validate_grant_operation(operation: object) -> list[SkillEgressTemplate]:
    """Check the one operation of a grant release and return its templates."""
    if (not isinstance(operation, dict) or
            set(operation) != {"kind", "skillId", "packageSha256", "egress", "expiresAtEpochMs", "ratePerHour"} or
            operation["kind"] != GRANT_KIND or not isinstance(operation["skillId"], str) or
            not SKILL_ID.fullmatch(operation["skillId"]) or
            not isinstance(operation["packageSha256"], str) or
            not re.fullmatch(r"[a-f0-9]{64}", operation["packageSha256"]) or
            not isinstance(operation["egress"], list) or not 1 <= len(operation["egress"]) <= MAX_TEMPLATES or
            type(operation["expiresAtEpochMs"]) is not int or
            type(operation["ratePerHour"]) is not int or
            not 1 <= operation["ratePerHour"] <= MAX_RATE_PER_HOUR):
        raise Denied("invalid_skill_grant")
    return [SkillEgressTemplate(item) for item in operation["egress"]]

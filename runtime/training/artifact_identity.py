"""Location-independent identity for versioned files and typed dependencies."""
import hashlib
import json
from pathlib import PurePosixPath, PureWindowsPath
import re


VERSION = 2
_digest = re.compile(r"[a-f0-9]{64}\Z")
_key = re.compile(r"[A-Za-z0-9][A-Za-z0-9._-]{0,127}\Z")


def digest(value):
    if not isinstance(value, str) or not _digest.fullmatch(value):
        raise ValueError("artifact identity needs a lowercase SHA-256")
    return value


def relative_path(value):
    if not isinstance(value, str) or not value or "\\" in value or "\x00" in value or PureWindowsPath(value).drive:
        raise ValueError("artifact file paths must be contained relative paths")
    path = PurePosixPath(value)
    if path.is_absolute() or ".." in path.parts or not path.parts or path.as_posix() != value:
        raise ValueError("artifact file paths must be canonical relative paths")
    return value


def dependencies(values):
    if not isinstance(values, list) or len(values) > 256:
        raise ValueError("artifact dependencies must be a list of at most 256 references")
    seen, result = set(), []
    for value in values:
        if not isinstance(value, dict) or set(value) != {"key", "kind", "format", "sha256"}:
            raise ValueError("artifact dependencies need key, kind, format and sha256")
        name = value["key"]
        if not isinstance(name, str) or not _key.fullmatch(name) or name in seen:
            raise ValueError("artifact dependency keys must be distinct contained names")
        if not isinstance(value["kind"], str) or not value["kind"] or not isinstance(value["format"], str):
            raise ValueError("artifact dependencies need a kind and a format")
        digest(value["sha256"])
        seen.add(name); result.append(dict(value))
    return sorted(result, key=lambda item: item["key"])


def identity(kind, artifact_format, files, references):
    if not isinstance(kind, str) or not kind or not isinstance(artifact_format, str):
        raise ValueError("artifact identity needs a kind and format")
    if not isinstance(files, list) or not files:
        raise ValueError("artifact identity needs a nonempty file manifest")
    entries, names = [], set()
    for entry in files:
        if not isinstance(entry, dict) or set(entry) != {"path", "size_bytes", "sha256"}:
            raise ValueError("artifact files need path, size_bytes and sha256")
        name = relative_path(entry["path"])
        if name in names or type(entry["size_bytes"]) is not int or entry["size_bytes"] < 0:
            raise ValueError("artifact file names must be distinct and sizes must be nonnegative integers")
        digest(entry["sha256"])
        names.add(name); entries.append(dict(entry))
    if any(parent.as_posix() in names for name in names for parent in PurePosixPath(name).parents):
        raise ValueError("an artifact file conflicts with another file directory")
    value = {"artifact_contract_version": VERSION, "kind": kind, "format": artifact_format,
             "files": sorted(entries, key=lambda item: item["path"]), "dependencies": dependencies(references)}
    return hashlib.sha256(json.dumps(value, sort_keys=True, separators=(",", ":"), ensure_ascii=False).encode()).hexdigest()


def validate_identity(value):
    if type(value.get("artifact_contract_version")) is not int or value["artifact_contract_version"] != VERSION:
        raise ValueError("import this saved resource into artifact contract v2 before use")
    actual = identity(value["kind"], value.get("format", ""), value["files"], value.get("dependencies", []))
    if actual != value.get("sha256"):
        raise ValueError("input artifact manifest identity changed")
    return value

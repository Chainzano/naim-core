"""Run JSON Schema checks in a process that can stop during a regex match."""

from __future__ import annotations

import json
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

MAX_VALIDATION_SECONDS = 5.0


def validate(schema: Any, instance: dict[str, Any] | None = None,
             deadline: float | None = None, *, output_schema: Any = None) -> str:
    """Return a data error or an empty string. Raise ValueError for bad schemas."""
    end = time.monotonic() + MAX_VALIDATION_SECONDS
    if deadline is not None:
        end = min(end, deadline)
    if time.monotonic() >= end:
        raise TimeoutError
    payload = json.dumps([schema, instance, output_schema],
                         separators=(",", ":")).encode("ascii")
    remaining = end - time.monotonic()
    if remaining <= 0:
        raise TimeoutError
    try:
        # run() kills the child and waits for it if communication times out.
        result = subprocess.run(
            [sys.executable, "-I", "-B", str(Path(__file__).resolve())],
            input=payload, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
            timeout=remaining, check=False)
    except subprocess.TimeoutExpired as error:
        raise TimeoutError from error
    except OSError as error:
        raise RuntimeError("Cannot start schema validation process") from error
    if time.monotonic() >= end:
        raise TimeoutError
    if result.returncode:
        raise RuntimeError("Schema validation process failed")
    invalid_schema, message = json.loads(result.stdout)
    if invalid_schema:
        raise ValueError(f"Invalid schema: {message}")
    return message


def _check(schema: Any, instance: dict[str, Any] | None,
           output_schema: Any) -> tuple[bool, str]:
    from jsonschema import Draft202012Validator
    from jsonschema.exceptions import SchemaError, ValidationError
    from referencing import Registry
    from referencing.exceptions import Unresolvable

    try:
        Draft202012Validator.check_schema(schema)
        if output_schema is not None:
            Draft202012Validator.check_schema(output_schema)
        if instance is not None:
            Draft202012Validator(schema, registry=Registry()).validate(instance)
    except SchemaError as error:
        return True, error.message[:500]
    except Unresolvable:
        return False, "unresolved schema reference"
    except ValidationError as error:
        return False, error.message[:500]
    except RecursionError:
        return True, "Schema recursion limit exceeded"
    return False, ""


if __name__ == "__main__":
    json.dump(_check(*json.load(sys.stdin)), sys.stdout)

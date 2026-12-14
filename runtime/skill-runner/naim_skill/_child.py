"""Entry of the skill program process. It runs only inside the sandbox.

The executor sends one start message. The process loads the skill chain,
checks the class hierarchy and runs the skill or its tests. All messages go
as JSON lines through private copies of stdin and stdout. Text that the
program prints goes to stderr, so it cannot change the protocol.
"""

from __future__ import annotations

import importlib
import io
import json
import os
import random
import sys
import unittest
from pathlib import Path
from typing import Any, TextIO

from ._context import Context, ContextError
from ._skill import Result, Skill, declared_effects
from . import testing

REPORT_LIMIT = 8000


class ContractViolation(Exception):
    """The skill package does not follow the program skill contract.

    `package` names the chain version that broke the contract, when the
    violation belongs to one class of the chain.
    """

    def __init__(self, reason: str,
                 package: dict[str, Any] | None = None) -> None:
        super().__init__(reason)
        self.package = package


class PipeChannel:
    """Sends context operations to the executor and waits for the answer."""

    def __init__(self, reader: TextIO, writer: TextIO) -> None:
        self._reader = reader
        self._writer = writer
        self._receipts: list[dict[str, Any]] = []

    def send(self, message: dict[str, Any]) -> None:
        self._writer.write(json.dumps(message, ensure_ascii=False,
                                      allow_nan=False) + "\n")
        self._writer.flush()

    def call(self, op: str, args: dict[str, Any]) -> Any:
        self.send({"type": "ctx", "op": op, "args": args})
        line = self._reader.readline()
        if not line:
            # The executor stops the program when it must wait for a client.
            raise SystemExit(0)
        reply = json.loads(line)
        if reply.get("type") != "ctx_result":
            raise SystemExit("The executor sent an unknown message")
        if reply.get("receipt") is not None:
            self._receipts.append(reply["receipt"])
        if not reply.get("ok"):
            raise ContextError(str(reply.get("error", "")))
        return reply.get("value")

    def progress(self, stage: str, percent: int | None) -> None:
        self.send({"type": "progress", "stage": stage, "percent": percent})

    def log(self, message: str) -> None:
        self.send({"type": "log", "message": message})

    def evidence(self) -> list[dict[str, Any]]:
        return list(self._receipts)


def load_chain(chain: list[dict[str, Any]]) -> type[Skill]:
    """Import the chain from the root skill to the called skill.

    Each class must have exactly one base: the class of the previous skill in
    the chain, or `Skill` for the root. Return the class of the called skill.
    """
    parent: type[Skill] = Skill
    for package in chain:
        parent = _load_class(package, parent)
    return parent


def _load_class(package: dict[str, Any], parent: type[Skill]) -> type[Skill]:
    def violation(reason: str) -> ContractViolation:
        return ContractViolation(reason, package)

    module_name, _, class_name = package["entrypoint"].partition(":")
    try:
        module = importlib.import_module(
            f"skills.{package['name']}.{module_name}")
    except Exception as error:
        raise violation(f"Cannot load {package['entrypoint']}: "
                        f"{type(error).__name__}: {error}") from error
    skill = vars(module).get(class_name)
    if not isinstance(skill, type) or not issubclass(skill, Skill):
        raise violation(f"{package['entrypoint']} is not a skill class")
    if skill.__bases__ != (parent,):
        raise violation(f"{class_name} must inherit only {parent.__name__}")
    if skill.run is not Skill.run:
        raise violation(f"{class_name} must not override run")
    if vars(skill).get("skill_id") != package["skillId"]:
        raise violation(f"{class_name}.skill_id must be {package['skillId']}")
    try:
        effects = declared_effects(skill)
    except ValueError as error:
        raise violation(str(error)) from error
    if effects != frozenset(package["effects"]):
        raise violation(f"{class_name}.effects differ from the version record")
    return skill


def _run(start: dict[str, Any], channel: PipeChannel) -> None:
    skill = load_chain(start["chain"])
    try:
        result = skill().run(start["arguments"], Context(channel))
    except ContextError as error:
        result = Result(status="error", message=str(error)[:2000])
    except Exception as error:  # The task failed; the contract is intact.
        result = Result(status="error",
                        message=f"{type(error).__name__}: {error}"[:2000])
    if not isinstance(result, Result):
        raise ContractViolation("run must return a Result")
    try:
        value = result.to_json()
    except (TypeError, ValueError) as error:
        raise ContractViolation(f"The result is not JSON data: {error}") \
            from error
    channel.send({"type": "result", "result": value})


def _test(start: dict[str, Any], channel: PipeChannel) -> None:
    load_chain(start["chain"])
    # Test pages answer only the declared public reads of the version.
    testing.declare_egress(start["chain"][-1].get("egress", []))
    name = start["chain"][-1]["name"]
    tests = Path(start["packageRoot"]) / "skills" / name / "tests"
    loader = unittest.TestLoader()
    suite = unittest.TestSuite()
    for path in sorted(tests.glob("test_*.py")):
        # A test module that cannot be imported becomes one failed test.
        suite.addTests(
            loader.loadTestsFromName(f"skills.{name}.tests.{path.stem}"))
    report = io.StringIO()
    result = unittest.TextTestRunner(stream=report, verbosity=2).run(suite)
    # Every test must run and pass. An expected failure is not a pass. The
    # executor counts skipped tests as not passed. This report is a quality
    # gate only: the tests run in the same process as the skill code.
    failed = (len(result.failures) + len(result.errors)
              + len(result.unexpectedSuccesses)
              + len(result.expectedFailures))
    channel.send({"type": "tests", "total": result.testsRun,
                  "failed": failed, "skipped": len(result.skipped),
                  "report": report.getvalue()[-REPORT_LIMIT:]})


def _seed_random_generators() -> None:
    """Make library randomness repeat, so that a replay takes the same path.

    Skill code gets random values only through ctx.random(). Libraries can
    still use the global generators, for example `DataFrame.sample`.
    """
    random.seed(0)
    try:
        import numpy
    except ImportError:
        return
    numpy.random.seed(0)


def main() -> None:
    _seed_random_generators()
    reader = os.fdopen(os.dup(0), "r", encoding="utf-8", newline="\n")
    writer = os.fdopen(os.dup(1), "w", encoding="utf-8", newline="\n")
    null = os.open(os.devnull, os.O_RDONLY)
    os.dup2(null, 0)
    os.close(null)
    os.dup2(2, 1)
    sys.stdout = sys.stderr
    channel = PipeChannel(reader, writer)
    start = json.loads(reader.readline())
    sys.path[:0] = start["paths"]
    try:
        if start["mode"] == "run":
            _run(start, channel)
        elif start["mode"] == "test":
            _test(start, channel)
        else:
            raise ContractViolation(f"Unknown mode {start['mode']}")
    except ContractViolation as error:
        message: dict[str, Any] = {"type": "violation", "reason": str(error)}
        if error.package is not None:
            message["skillId"] = error.package["skillId"]
            message["version"] = error.package["version"]
        channel.send(message)

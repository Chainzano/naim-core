"""Executor of program skill calls.

One call runs one skill version in the sandbox. Every context operation goes
to the call journal. When the program needs an operation that only the client
can do, the executor stops the program and returns the pending operation.
After the client answers, the caller runs the call again with the longer
journal. The program then gets the known results from the journal, so no
effect happens twice and no process waits for a client between requests.
"""

from __future__ import annotations

import json
import queue
import random
import threading
import time
from collections.abc import Callable, Mapping, Sequence
from dataclasses import dataclass, field
from datetime import datetime, timezone
from pathlib import Path
from typing import Any

from jsonschema import Draft202012Validator
from jsonschema.exceptions import SchemaError, ValidationError
from referencing import Registry
from referencing.exceptions import Unresolvable

from naim_skill._operations import (CTX_GROUPS, EFFECTS, EXECUTOR_GROUPS,
                                    OPERATIONS, Operation)
from naim_skill._skill import STATUSES

from .checks import SKILL_ID, module_name
from .sandbox import Launched, Launcher, PackageMount

# The runtime and the pinned library set of this executor. The controller
# sends a call to a client executor only when both names match the version.
RUNTIME = "python-3.13"
LIBRARIES = "naim-skill-libs-2026.11"
MAX_DEPTH = 4
# Line limits by message type. The limit applies before the line is parsed,
# because a parsed JSON value can need much more memory than its text.
CTX_MESSAGE_LIMIT = 4 * 1024 * 1024
SMALL_MESSAGE_LIMIT = 64 * 1024
MESSAGE_ENVELOPE = 1024
JOURNAL_LIMIT = 32 * 1024 * 1024
STDERR_LIMIT = 16 * 1024
LOG_LIMIT = 100
PROGRESS_LIMIT = 50
PROGRESS_INTERVAL = 0.2
# Read chunks of the program output that wait for the session. The bound
# keeps a program that writes without a stop from filling the memory.
CHUNK_SIZE = 65536
CHUNKS_IN_FLIGHT = 16
STOP_TIMEOUT = 5.0


def canonical(value: Any) -> str:
    return json.dumps(value, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False, allow_nan=False)


def _reject_constant(name: str) -> Any:
    raise ValueError(f"{name} is not JSON data")


@dataclass(frozen=True)
class Limits:
    timeout_ms: int = 30_000
    memory_mb: int = 512
    output_kb: int = 256
    ctx_calls: int = 50

    def __post_init__(self) -> None:
        for name in ("timeout_ms", "memory_mb", "output_kb", "ctx_calls"):
            value = getattr(self, name)
            if not isinstance(value, int) or value <= 0:
                raise ValueError(f"{name} must be a positive integer")

    @classmethod
    def from_json(cls, value: Mapping[str, Any]) -> Limits:
        return cls(**{name: value[name] for name in
                      ("timeout_ms", "memory_mb", "output_kb", "ctx_calls")
                      if name in value})


@dataclass(frozen=True)
class SkillPackage:
    """One approved skill version and the folder of its package files."""

    skill_id: str
    version: int
    entrypoint: str
    effects: frozenset[str]
    directory: Path
    # The context groups that the version declares (`ctxGroups`).
    ctx_groups: frozenset[str] = frozenset()
    # The declared public GET templates (`egress`). Skill tests answer only
    # the URLs that match them.
    egress: tuple[Any, ...] = ()

    def start_record(self) -> dict[str, Any]:
        return {"skillId": self.skill_id, "version": self.version,
                "name": module_name(self.skill_id),
                "entrypoint": self.entrypoint,
                "effects": sorted(self.effects),
                "egress": list(self.egress)}


@dataclass(frozen=True)
class JournalEntry:
    seq: int
    op: str
    args: dict[str, Any]
    ok: bool
    value: Any = None
    error: str = ""
    receipt: dict[str, Any] | None = None

    def to_json(self) -> dict[str, Any]:
        return {"seq": self.seq, "op": self.op, "args": self.args,
                "ok": self.ok, "value": self.value, "error": self.error,
                "receipt": self.receipt}

    @classmethod
    def from_json(cls, value: Mapping[str, Any]) -> JournalEntry:
        return cls(seq=value["seq"], op=value["op"], args=value["args"],
                   ok=value["ok"], value=value.get("value"),
                   error=value.get("error", ""), receipt=value.get("receipt"))


@dataclass(frozen=True)
class PendingCall:
    """A context operation that the client must do before the call goes on."""

    seq: int
    op: str
    args: dict[str, Any]
    effect: str
    group: str

    def complete(self, value: Any,
                 receipt: dict[str, Any] | None = None) -> JournalEntry:
        return JournalEntry(self.seq, self.op, self.args, True, value,
                            receipt=receipt)

    def fail(self, error: str,
             receipt: dict[str, Any] | None = None) -> JournalEntry:
        return JournalEntry(self.seq, self.op, self.args, False, error=error,
                            receipt=receipt)

    def to_json(self) -> dict[str, Any]:
        return {"seq": self.seq, "op": self.op, "args": self.args,
                "effect": self.effect, "group": self.group}


@dataclass(frozen=True)
class Outcome:
    """`completed`, `suspended` or `failed`.

    A non-empty `violation` means that the skill version broke its contract.
    The owner of the version must revoke it. Other failures are task errors.
    """

    status: str
    result: dict[str, Any] | None = None
    pending: PendingCall | None = None
    journal: tuple[JournalEntry, ...] = ()
    error: str = ""
    violation: str = ""
    log: tuple[str, ...] = ()
    stderr: str = ""
    duration_ms: int = 0
    # The chain version that the program process named for the violation.
    # None means the called version. See `_violation`.
    violation_source: dict[str, Any] | None = None

    def to_json(self) -> dict[str, Any]:
        return {"status": self.status, "result": self.result,
                "pending": self.pending.to_json() if self.pending else None,
                "journal": [entry.to_json() for entry in self.journal],
                "error": self.error, "violation": self.violation,
                "violationSource": self.violation_source,
                "log": list(self.log), "stderr": self.stderr,
                "durationMs": self.duration_ms}


@dataclass(frozen=True)
class TestReport:
    total: int = 0
    failed: int = 0
    skipped: int = 0
    report: str = ""
    error: str = ""
    violation: str = ""
    violation_source: dict[str, Any] | None = None

    @property
    def passed(self) -> bool:
        """Every test ran and passed. This is a quality gate, not security."""
        return (not self.error and not self.violation and self.total > 0
                and self.failed == 0 and self.skipped == 0)

    def to_json(self) -> dict[str, Any]:
        return {"passed": self.passed, "total": self.total,
                "failed": self.failed, "skipped": self.skipped,
                "report": self.report, "error": self.error,
                "violation": self.violation,
                "violationSource": self.violation_source}


@dataclass(frozen=True)
class BackendReply:
    value: Any
    receipt: dict[str, Any] | None = None


class BackendError(Exception):
    """A backend could not do the operation. This is a task error."""

    def __init__(self, message: str,
                 receipt: dict[str, Any] | None = None) -> None:
        super().__init__(message)
        self.receipt = receipt


# A backend gets the operation, its arguments and the seconds left until the
# call deadline. It must answer in that time or raise BackendError.
Backend = Callable[[str, dict[str, Any], float], BackendReply]


class _Stop(Exception):
    def __init__(self, error: str = "", violation: str = "",
                 source: dict[str, Any] | None = None) -> None:
        super().__init__(error or violation)
        self.error = error
        self.violation = violation
        self.source = source


def _violation(message: dict[str, Any],
               chain: Sequence[SkillPackage]) -> _Stop:
    """Read a violation message of the program process.

    The process names the chain version of the failed class. The name is a
    hint from untrusted code: the owner of the versions must check it, for
    example with the tests of that version, before it revokes an ancestor.
    """
    source = None
    named = {"skillId": message.get("skillId"),
             "version": message.get("version")}
    if any(named == {"skillId": package.skill_id, "version": package.version}
           for package in chain):
        source = named
    return _Stop(violation=str(message.get("reason", ""))[:2000],
                 source=source)


class _Session:
    """Line protocol with one program process, bounded by a deadline.

    Threads read stdout and stderr and write stdin, so the session works with
    the pipes of every platform.
    """

    def __init__(self, launched: Launched, deadline: float,
                 result_limit: int) -> None:
        self.launched = launched
        self.process = launched.process
        self.deadline = deadline
        self.result_limit = result_limit
        self.buffer = bytearray()
        self.stderr = bytearray()
        self.limit_error = ""
        self._eof = False
        self._chunks: queue.Queue[bytes] = queue.Queue(CHUNKS_IN_FLIGHT)
        self._threads = [threading.Thread(target=target, daemon=True)
                         for target in (self._read_stdout, self._drain_stderr)]
        for thread in self._threads:
            thread.start()

    def _read_stdout(self) -> None:
        stream = self.process.stdout
        try:
            for chunk in iter(lambda: stream.read1(CHUNK_SIZE), b""):
                self._chunks.put(chunk)
        except (OSError, ValueError):
            pass
        self._chunks.put(b"")

    def _drain_stderr(self) -> None:
        stream = self.process.stderr
        try:
            for chunk in iter(lambda: stream.read1(4096), b""):
                self.stderr += chunk
                del self.stderr[:-STDERR_LIMIT]
        except (OSError, ValueError):
            pass

    def _remaining(self) -> float:
        remaining = self.deadline - time.monotonic()
        if remaining <= 0:
            raise _Stop(error="timeout")
        return remaining

    def send(self, message: dict[str, Any]) -> None:
        data = (canonical(message) + "\n").encode("utf-8")

        def write() -> None:
            try:
                self.process.stdin.write(data)
                self.process.stdin.flush()
            except (OSError, ValueError):
                pass  # The program ended; receive() reports it.

        writer = threading.Thread(target=write, daemon=True)
        writer.start()
        writer.join(self._remaining())
        if writer.is_alive():
            # The program does not read. stop() ends it and the write.
            raise _Stop(error="timeout")

    def _check_size(self, size: int) -> None:
        """Stop when the current line is larger than its message type allows.

        The child writes the type first. A line without a known start can be
        only a small message.
        """
        head = bytes(self.buffer[:32])
        if head.startswith(b'{"type": "result"'):
            if size > self.result_limit:
                raise _Stop(error="output_limit")
        elif size > (CTX_MESSAGE_LIMIT if head.startswith(b'{"type": "ctx"')
                     else SMALL_MESSAGE_LIMIT):
            raise _Stop(error="message_limit")

    def receive(self) -> dict[str, Any] | None:
        while b"\n" not in self.buffer:
            self._check_size(len(self.buffer))
            if self._eof:
                return None
            try:
                chunk = self._chunks.get(timeout=self._remaining())
            except queue.Empty:
                continue
            if not chunk:
                self._eof = True
                continue
            self.buffer += chunk
        self._check_size(self.buffer.index(b"\n"))
        line, _, rest = bytes(self.buffer).partition(b"\n")
        self.buffer = bytearray(rest)
        try:
            message = json.loads(line, parse_constant=_reject_constant)
        except (ValueError, RecursionError) as error:
            raise _Stop(violation="protocol: the program wrote invalid data") \
                from error
        if not isinstance(message, dict):
            raise _Stop(violation="protocol: the program wrote invalid data")
        return message

    def stop(self) -> str:
        if self.process.poll() is None:
            self.launched.kill(self.process)
        self.process.wait()
        self.limit_error = self.launched.limit_error()
        # The reader ends at the end of the output; it can wait for space.
        stopped = time.monotonic() + STOP_TIMEOUT
        while self._threads[0].is_alive() and time.monotonic() < stopped:
            try:
                self._chunks.get(timeout=0.05)
            except queue.Empty:
                pass
        self._threads[1].join(timeout=STOP_TIMEOUT)
        for stream in (self.process.stdin, self.process.stdout,
                       self.process.stderr):
            try:
                stream.close()
            except OSError:
                pass
        self.launched.cleanup()
        return self.stderr.decode("utf-8", "replace")


@dataclass
class _CallState:
    journal: list[JournalEntry]
    replay: int
    effects: frozenset[str]
    groups: frozenset[str]
    limits: Limits
    deadline: float
    journal_bytes: int = 0
    calls: int = 0
    progress: int = 0
    last_progress: float = 0.0
    log: list[str] = field(default_factory=list)


class SkillRunner:
    """Runs program skill calls and package tests."""

    def __init__(self, launcher: Launcher,
                 backends: Mapping[str, Backend] | None = None, *,
                 clock: Callable[[], datetime] | None = None,
                 random_source: Callable[[], float] | None = None,
                 on_progress: Callable[[str, int | None], None] | None = None
                 ) -> None:
        self.launcher = launcher
        self.backends = dict(backends or {})
        self.clock = clock or (lambda: datetime.now(timezone.utc))
        self.random_source = random_source or random.SystemRandom().random
        self.on_progress = on_progress

    @staticmethod
    def _check_chain(chain: Sequence[SkillPackage]) -> None:
        if not 1 <= len(chain) <= MAX_DEPTH:
            raise ValueError(f"A skill chain has 1 to {MAX_DEPTH} versions")
        ids = [package.skill_id for package in chain]
        if len(set(ids)) != len(ids):
            raise ValueError("The skill chain has a cycle")
        parent_groups: frozenset[str] = frozenset()
        for package in chain:
            if not SKILL_ID.match(package.skill_id):
                raise ValueError(f"Invalid skill id {package.skill_id}")
            if not package.effects <= EFFECTS:
                raise ValueError(f"Unknown effects in {package.skill_id}")
            if not package.ctx_groups <= CTX_GROUPS:
                raise ValueError(f"Unknown ctxGroups in {package.skill_id}")
            # The parent code runs in the call of the child.
            if not parent_groups <= package.ctx_groups:
                raise ValueError(f"{package.skill_id} must declare the "
                                 "ctxGroups of its parent")
            parent_groups = package.ctx_groups
            if not package.directory.is_dir():
                raise ValueError(f"No package folder for {package.skill_id}")

    def _launch(self, chain: Sequence[SkillPackage], limits: Limits,
                started: float) -> _Session:
        mounts = [PackageMount(module_name(package.skill_id),
                               package.directory) for package in chain]
        launched = self.launcher.start(mounts, limits.memory_mb,
                                       limits.timeout_ms)
        return _Session(launched, started + limits.timeout_ms / 1000,
                        limits.output_kb * 1024 + MESSAGE_ENVELOPE)

    @staticmethod
    def _start(session: _Session, mode: str, chain: Sequence[SkillPackage],
               arguments: dict[str, Any]) -> None:
        session.send({"type": "start", "mode": mode,
                      "paths": session.launched.paths,
                      "packageRoot": session.launched.package_root,
                      "chain": [package.start_record() for package in chain],
                      "arguments": arguments,
                      "limits": session.launched.start_limits})

    def run(self, chain: Sequence[SkillPackage], arguments: dict[str, Any], *,
            input_schema: Mapping[str, Any], output_schema: Mapping[str, Any],
            limits: Limits = Limits(),
            journal: Sequence[JournalEntry] = ()) -> Outcome:
        """Run one call of the last skill in `chain`.

        `chain` lists the versions from the root skill to the called skill.
        `journal` holds the operations of earlier runs of the same call.
        """
        started = time.monotonic()
        self._check_chain(chain)
        for index, entry in enumerate(journal):
            if entry.seq != index:
                raise ValueError("The journal entries are not in order")
        try:
            Draft202012Validator.check_schema(input_schema)
            Draft202012Validator.check_schema(output_schema)
        except SchemaError as error:
            raise ValueError(f"Invalid schema: {error.message}") from error
        try:
            Draft202012Validator(input_schema, registry=Registry()).validate(arguments)
        except Unresolvable:
            return Outcome("failed", journal=tuple(journal),
                           error="invalid_arguments: unresolved schema reference")
        except ValidationError as error:
            return Outcome("failed", journal=tuple(journal),
                           error=f"invalid_arguments: {error.message}")
        state = _CallState(list(journal), len(journal), chain[-1].effects,
                           chain[-1].ctx_groups, limits,
                           started + limits.timeout_ms / 1000,
                           sum(len(canonical(entry.to_json()))
                               for entry in journal))
        session = self._launch(chain, limits, started)
        outcome: Outcome | None = None
        error = violation = ""
        source: dict[str, Any] | None = None
        try:
            self._start(session, "run", chain, arguments)
            outcome = self._loop(session, state, chain, output_schema)
        except _Stop as stop:
            error, violation, source = stop.error, stop.violation, stop.source
        except Exception as failure:  # A backend or host fault, not the skill.
            error = f"executor_error: {type(failure).__name__}: {failure}"
        finally:
            stderr = session.stop()
        duration = int((time.monotonic() - started) * 1000)
        if error.startswith("program_exit") and session.limit_error:
            error = session.limit_error
        if outcome is None:
            outcome = Outcome("failed", error=error, violation=violation,
                              violation_source=source)
        return Outcome(outcome.status, outcome.result, outcome.pending,
                       tuple(state.journal), outcome.error, outcome.violation,
                       tuple(state.log), stderr, duration,
                       outcome.violation_source)

    def _loop(self, session: _Session, state: _CallState,
              chain: Sequence[SkillPackage],
              output_schema: Mapping[str, Any]) -> Outcome:
        while True:
            message = session.receive()
            if message is None:
                code = session.process.wait()
                raise _Stop(error=f"program_exit: code {code}")
            kind = message.get("type")
            if kind == "ctx":
                pending = self._operation(session, state, message)
                if pending is not None:
                    return Outcome("suspended", pending=pending)
            elif kind == "progress":
                self._progress(state, message)
            elif kind == "log":
                if len(state.log) < LOG_LIMIT:
                    state.log.append(str(message.get("message", ""))[:1000])
            elif kind == "result":
                return self._finish(session, state, message, output_schema)
            elif kind == "violation":
                raise _violation(message, chain)
            else:
                raise _Stop(violation=f"protocol: unknown message {kind}")

    def _operation(self, session: _Session, state: _CallState,
                   message: dict[str, Any]) -> PendingCall | None:
        op, args = message.get("op"), message.get("args")
        if not isinstance(op, str) or op not in OPERATIONS \
                or not isinstance(args, dict):
            raise _Stop(violation=f"unknown_operation: {str(op)[:100]}")
        operation: Operation = OPERATIONS[op]
        if operation.effect != "none" and operation.effect not in state.effects:
            raise _Stop(violation=f"undeclared_effect: {op} needs "
                                  f"'{operation.effect}'")
        if operation.group not in EXECUTOR_GROUPS \
                and operation.group not in state.groups:
            raise _Stop(violation=f"undeclared_group: {op}")
        state.calls += 1
        if state.calls > state.limits.ctx_calls:
            raise _Stop(error="ctx_call_limit")
        seq = state.calls - 1
        if seq < state.replay:
            entry = state.journal[seq]
            if entry.op != op or canonical(entry.args) != canonical(args):
                raise _Stop(violation="journal_mismatch: operation "
                                      f"{seq} differs from the journal")
        else:
            entry = self._new_entry(seq, operation, args, state.deadline)
            if entry is None:
                return PendingCall(seq, op, args, operation.effect,
                                   operation.group)
            state.journal_bytes += len(canonical(entry.to_json()))
            if state.journal_bytes > JOURNAL_LIMIT:
                raise _Stop(error="journal_limit")
            state.journal.append(entry)
            if time.monotonic() > state.deadline:
                # A slow backend may have done its effect. Its entry stays in
                # the outcome journal with the receipt.
                raise _Stop(error="timeout")
        session.send({"type": "ctx_result", "ok": entry.ok,
                      "value": entry.value, "error": entry.error,
                      "receipt": entry.receipt})
        return None

    def _new_entry(self, seq: int, operation: Operation, args: dict[str, Any],
                   deadline: float) -> JournalEntry | None:
        if operation.group == "clock":
            return JournalEntry(seq, operation.name, args, True,
                                self.clock().astimezone(timezone.utc)
                                .isoformat())
        if operation.group == "random":
            return JournalEntry(seq, operation.name, args, True,
                                float(self.random_source()))
        backend = self.backends.get(operation.group)
        if backend is None:
            return None
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise _Stop(error="timeout")
        try:
            reply = backend(operation.name, args, remaining)
        except BackendError as error:
            entry = JournalEntry(seq, operation.name, args, False,
                                 error=str(error), receipt=error.receipt)
        else:
            entry = JournalEntry(seq, operation.name, args, True, reply.value,
                                 receipt=reply.receipt)
        return entry

    def _progress(self, state: _CallState, message: dict[str, Any]) -> None:
        if self.on_progress is None or state.calls < state.replay:
            return  # A replay repeats stages that the client already saw.
        now = time.monotonic()
        if (state.progress >= PROGRESS_LIMIT
                or now - state.last_progress < PROGRESS_INTERVAL):
            return
        stage, percent = message.get("stage"), message.get("percent")
        if not isinstance(stage, str) or not (
                percent is None or isinstance(percent, int)):
            return
        state.progress += 1
        state.last_progress = now
        try:
            self.on_progress(stage[:200], percent)
        except Exception:  # A status line fault must not stop the call.
            pass

    def _finish(self, session: _Session, state: _CallState,
                message: dict[str, Any],
                output_schema: Mapping[str, Any]) -> Outcome:
        result = message.get("result")
        if (not isinstance(result, dict) or result.get("status") not in STATUSES
                or not isinstance(result.get("data"), dict)
                or not isinstance(result.get("message"), str)):
            raise _Stop(violation="result_shape: the result is not a Result")
        if state.calls < state.replay:
            raise _Stop(violation="journal_mismatch: the program ended before "
                                  "the journal")
        if result["status"] == "ok":
            try:
                Draft202012Validator(output_schema, registry=Registry()).validate(
                    result["data"])
            except Unresolvable as error:
                raise _Stop(violation="output_schema: unresolved schema reference") from error
            except ValidationError as error:
                raise _Stop(violation=f"output_schema: {error.message}") \
                    from error
        evidence = [entry.receipt for entry in state.journal
                    if entry.receipt is not None]
        return Outcome("completed", result={
            "status": result["status"], "data": result["data"],
            "evidence": evidence, "message": result["message"][:2000]})

    def run_tests(self, chain: Sequence[SkillPackage],
                  limits: Limits = Limits()) -> TestReport:
        """Run the tests in the `tests` folder of the last package."""
        started = time.monotonic()
        self._check_chain(chain)
        session = self._launch(chain, limits, started)
        report: TestReport | None = None
        try:
            self._start(session, "test", chain, {})
            message = session.receive()
            if message is None:
                report = TestReport(
                    error=f"program_exit: code {session.process.wait()}")
            elif message.get("type") == "tests":
                counts = [message.get(name) for name in
                          ("total", "failed", "skipped")]
                if not all(isinstance(count, int) and count >= 0
                           for count in counts):
                    raise _Stop(violation="protocol: invalid test counts")
                report = TestReport(*counts,
                                    report=str(message.get("report", "")))
            elif message.get("type") == "violation":
                stop = _violation(message, chain)
                report = TestReport(violation=stop.violation,
                                    violation_source=stop.source)
            else:
                report = TestReport(violation="protocol: skill tests must use "
                                              "naim_skill.testing")
        except _Stop as stop:
            report = TestReport(error=stop.error, violation=stop.violation)
        except Exception as failure:  # A host fault, not the skill.
            report = TestReport(
                error=f"executor_error: {type(failure).__name__}: {failure}")
        finally:
            stderr = session.stop()
        if report.error.startswith("program_exit") and session.limit_error:
            report = TestReport(error=session.limit_error)
        if report.error.startswith("program_exit"):
            report = TestReport(error=f"{report.error}\n{stderr[-2000:]}")
        return report

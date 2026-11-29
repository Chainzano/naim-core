"""Operations that a program skill can ask through its context.

This table is the single source of the effect and the owner group of each
operation. The skill program, the test context and the executor use it.
"""

from __future__ import annotations

from dataclasses import dataclass

EFFECTS = frozenset({"none", "read", "write", "network", "device"})

# Groups that the executor answers itself. Their results go to the call
# journal, so that a replay gives the program the same values.
EXECUTOR_GROUPS = frozenset({"clock", "random"})

# Groups that a version declares in `ctxGroups`. The controller places a call
# by them: `files`, `devices` and `ui` hold user data on the client device.
# `service` reads the services that the operator set for the plane. The
# executor refuses an operation of a group that the version does not declare.
CTX_GROUPS = frozenset({"files", "devices", "ui", "knowledge", "http", "service"})
# The largest part of a file that one files.read_bytes operation returns.
MAX_READ_BYTES = 2 * 1024 * 1024


@dataclass(frozen=True)
class Operation:
    name: str
    effect: str
    group: str


OPERATIONS: dict[str, Operation] = {
    operation.name: operation
    for operation in (
        Operation("files.list", "read", "files"),
        Operation("files.read_bytes", "read", "files"),
        Operation("files.write_bytes", "write", "files"),
        Operation("knowledge.search", "read", "knowledge"),
        Operation("knowledge.read", "read", "knowledge"),
        Operation("knowledge.get", "read", "knowledge"),
        Operation("knowledge.put", "write", "knowledge"),
        Operation("knowledge.delete", "write", "knowledge"),
        Operation("http.get", "network", "http"),
        Operation("service.get", "read", "service"),
        Operation("devices.command", "device", "devices"),
        Operation("ui.action", "device", "ui"),
        Operation("clock.now", "none", "clock"),
        Operation("random.float", "none", "random"),
    )
}


def operation(name: str) -> Operation:
    """Return the operation or raise KeyError for an unknown name."""
    return OPERATIONS[name]

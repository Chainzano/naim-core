"""Per-call cgroup v2 limits of skill programs.

In a plane the service runs in its own user, mount and cgroup namespaces
(see `entrypoint.sh`) and mounts a new cgroup2 file system at
/run/naim-cgroup. The root of that mount is the cgroup of the container.
hostd delegates it to the service user with the root-owned helper
`skill-runner-cgroup.py`, as in the "Delegation" rules of the kernel cgroup v2
documentation. Until the delegation is done, `ensure()` returns False and the
service tries again on the next request.

Layout under the root:

    supervisor/       the service process and `docker exec` processes
    calls/<id>/       one program process tree with its limits

A cgroup with enabled controllers cannot have processes of its own, so the
service moves every process of the root to `supervisor/` before it enables
the controllers.
"""

from __future__ import annotations

import ctypes
import ctypes.util
import errno
import os
import secrets
import threading
import time
from dataclasses import dataclass
from pathlib import Path

DEFAULT_ROOT = Path("/run/naim-cgroup")
CONTROLLERS = ("memory", "pids", "cpu")
# Memory of the interpreter and the pinned libraries above the program limit.
INTERPRETER_MEMORY_MB = 64
CALL_PIDS = 8
# One CPU: the full period in each period.
CALL_CPU = "100000 100000"
CGROUP2_MAGIC = 0x63677270
REMOVE_TIMEOUT = 5.0


def _write(path: Path, value: str) -> None:
    with open(path, "w", encoding="ascii") as stream:
        stream.write(value)


def is_cgroup2(path: Path) -> bool:
    """Return True when `path` is the root of a cgroup2 mount."""
    try:
        return _fs_type(path) == CGROUP2_MAGIC
    except OSError:
        return False


def _fs_type(path: Path) -> int:
    """Return the file system magic number of `path` (Linux statfs)."""

    class StatFs(ctypes.Structure):
        _fields_ = [("f_type", ctypes.c_long), ("rest", ctypes.c_byte * 112)]

    libc = ctypes.CDLL(ctypes.util.find_library("c"), use_errno=True)
    result = StatFs()
    if libc.statfs(os.fsencode(path), ctypes.byref(result)) != 0:
        raise OSError(ctypes.get_errno(), "statfs failed", str(path))
    return result.f_type & 0xFFFFFFFF


def mount_cgroup2(root: Path) -> None:
    """Mount a new cgroup2 file system at `root`.

    It needs CAP_SYS_ADMIN in the user namespace that owns the cgroup
    namespace of the process: `unshare --user --map-root-user --mount
    --cgroup` gives it. The mount uses the mount(2) call directly, because
    the new mount API of util-linux needs more system calls in the seccomp
    profile of the container.
    """
    if is_cgroup2(root):
        return
    libc = ctypes.CDLL(ctypes.util.find_library("c"), use_errno=True)
    flags = 0x2 | 0x4 | 0x8  # MS_NOSUID | MS_NODEV | MS_NOEXEC
    if libc.mount(b"cgroup2", os.fsencode(root), b"cgroup2", flags, None) != 0:
        code = ctypes.get_errno()
        raise OSError(code, f"cgroup2 mount failed: {os.strerror(code)}",
                      str(root))


@dataclass
class CallCgroup:
    """The cgroup of one program process tree."""

    path: Path

    def limit_memory(self, memory_mb: int) -> None:
        """Set the memory limit: the program limit and the interpreter."""
        limit = (memory_mb + INTERPRETER_MEMORY_MB) * 1024 * 1024
        _write(self.path / "memory.max", str(limit))

    def attach(self, pid: int) -> None:
        _write(self.path / "cgroup.procs", str(pid))

    def memory_limit_hit(self) -> bool:
        try:
            events = (self.path / "memory.events").read_text(encoding="ascii")
        except OSError:
            return False
        for line in events.splitlines():
            name, _, count = line.partition(" ")
            if name == "oom_kill" and count.strip() not in ("", "0"):
                return True
        return False

    def remove(self) -> None:
        """Stop every process of the call and remove its cgroup."""
        try:
            _write(self.path / "cgroup.kill", "1")
        except OSError:
            pass
        deadline = time.monotonic() + REMOVE_TIMEOUT
        while True:
            try:
                self.path.rmdir()
                return
            except FileNotFoundError:
                return
            except OSError as error:
                if error.errno != errno.EBUSY or time.monotonic() > deadline:
                    return
            time.sleep(0.01)


class CgroupManager:
    """Creates the call cgroups under a delegated cgroup2 root."""

    def __init__(self, root: Path = DEFAULT_ROOT) -> None:
        self.root = root
        self._lock = threading.Lock()
        self._ready = False

    @property
    def ready(self) -> bool:
        return self._ready

    def ensure(self) -> bool:
        """Prepare the layout once. Return True when call cgroups work."""
        if self._ready:
            return True
        with self._lock:
            if not self._ready:
                try:
                    self._prepare()
                    self._ready = True
                except OSError:
                    self._ready = False
        return self._ready

    def _prepare(self) -> None:
        if not (self.root / "cgroup.procs").is_file():
            raise FileNotFoundError(errno.ENOENT, "no cgroup2 root",
                                    str(self.root))
        available = (self.root / "cgroup.controllers").read_text(
            encoding="ascii").split()
        missing = [name for name in CONTROLLERS if name not in available]
        if missing:
            raise OSError(errno.ENOTSUP,
                          "cgroup controllers are not available: "
                          + " ".join(missing))
        supervisor = self.root / "supervisor"
        calls = self.root / "calls"
        supervisor.mkdir(exist_ok=True)
        calls.mkdir(exist_ok=True)
        # Move the service and all other processes out of the root.
        for _ in range(3):
            pids = (self.root / "cgroup.procs").read_text(
                encoding="ascii").split()
            if not pids:
                break
            for pid in pids:
                try:
                    _write(supervisor / "cgroup.procs", pid)
                except ProcessLookupError:
                    pass
        enable = " ".join(f"+{name}" for name in CONTROLLERS)
        _write(self.root / "cgroup.subtree_control", enable)
        _write(calls / "cgroup.subtree_control", enable)

    def create_call(self, memory_mb: int) -> CallCgroup:
        """Create the cgroup of one program with its limits."""
        path = self.root / "calls" / secrets.token_hex(8)
        path.mkdir()
        call = CallCgroup(path)
        try:
            call.limit_memory(memory_mb)
            if (path / "memory.swap.max").exists():
                _write(path / "memory.swap.max", "0")
            _write(path / "memory.oom.group", "1")
            _write(path / "pids.max", str(CALL_PIDS))
            _write(path / "cpu.max", CALL_CPU)
        except OSError:
            call.remove()
            raise
        return call

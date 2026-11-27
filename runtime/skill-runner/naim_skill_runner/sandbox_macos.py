"""macOS launcher of skill programs: Seatbelt through `sandbox-exec`.

    /usr/bin/sandbox-exec -p PROFILE <python> -S -s -P -c BOOT

The profile denies all by default. The program can execute only its Python
interpreter, read the system libraries, the interpreter, the pinned libraries,
`naim_skill` and the packages of its chain, and read and write only its call
temporary folder. It has no network and cannot start processes. It can read
file metadata outside the home folder; in the home folder only of the
folders that it reads and of their parent folders. In a profile the last
rule that matches wins. App Sandbox
needs a signed application with entitlements, so it does not fit unsigned
development builds.

macOS refuses RLIMIT_AS, RLIMIT_DATA and RLIMIT_RSS. A watchdog thread in
the trusted runner reads the physical footprint of the program every 100 ms
(`proc_pid_rusage`) and stops the program above its limit: `memory_limit`.
"""

from __future__ import annotations

import ctypes
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
from collections.abc import Sequence
from pathlib import Path

from .cgroups import INTERPRETER_MEMORY_MB
from .sandbox import (ENVIRONMENT, NAIM_SKILL, PYTHON_FLAGS, Launched,
                      PackageMount, _popen, boot_code, file_limits,
                      library_root, link_packages, python_prefix)

SANDBOX_EXEC = "/usr/bin/sandbox-exec"
WATCH_INTERVAL = 0.1
RUSAGE_INFO_V0 = 0
PROFILE = """(version 1)
(deny default)
(allow process-exec (literal {python}))
(allow file-read*
{reads})
(allow file-read-metadata)
(deny file-read-metadata (subpath {home}))
(allow file-read-metadata
{metadata})
(allow file-read* file-write* (subpath {temp}))
(allow sysctl-read)
"""
# Folders that every program reads: the system libraries and the shared
# library cache.
SYSTEM_READS = ("/System", "/usr/lib", "/private/var/db/dyld")
# Python reads the root folder entry at start; without it the interpreter
# stops with SIGABRT.
LITERAL_READS = ("/", "/dev/null", "/dev/urandom")


def _text(value: str | Path) -> str:
    """Return a profile string. JSON string escapes are valid there."""
    return json.dumps(str(value), ensure_ascii=False)


class _RusageInfo(ctypes.Structure):
    """`struct rusage_info_v0` of <sys/resource.h>."""

    _fields_ = [("uuid", ctypes.c_uint8 * 16),
                *((name, ctypes.c_uint64) for name in (
                    "user_time", "system_time", "pkg_idle_wkups",
                    "interrupt_wkups", "pageins", "wired_size",
                    "resident_size", "phys_footprint", "proc_start_abstime",
                    "proc_exit_abstime"))]


def phys_footprint(pid: int) -> int | None:
    """Return the physical footprint of a process in bytes, or None."""
    libc = ctypes.CDLL("/usr/lib/libSystem.B.dylib", use_errno=True)
    info = _RusageInfo()
    if libc.proc_pid_rusage(pid, RUSAGE_INFO_V0, ctypes.byref(info)) != 0:
        return None
    return int(info.phys_footprint)


class _MemoryWatch:
    """Stops a process group when its footprint is above a limit."""

    def __init__(self, process: subprocess.Popen[bytes],
                 limit_bytes: int) -> None:
        self.process = process
        self.pid = process.pid
        self.limit_bytes = limit_bytes
        self.hit = False
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._watch, daemon=True)
        self._thread.start()

    def _watch(self) -> None:
        while not self._stop.wait(WATCH_INTERVAL):
            footprint = phys_footprint(self.pid)
            # poll() keeps the PID ours: an ended child that was not waited
            # for stays a zombie, so its PID is not given to another process.
            if footprint is None or self.process.poll() is not None:
                return  # The process ended.
            if footprint > self.limit_bytes:
                self.hit = True
                try:
                    os.killpg(self.pid, signal.SIGKILL)
                except ProcessLookupError:
                    pass
                return

    def stop(self) -> None:
        self._stop.set()
        self._thread.join(timeout=1)


class SeatbeltLauncher:
    """Runs a skill program under a Seatbelt profile (macOS)."""

    name = "seatbelt"
    blocks_exec = True

    def __init__(self, python: str | None = None, *,
                 libraries: Path | None = None,
                 sandbox_exec: str = SANDBOX_EXEC) -> None:
        if not Path(sandbox_exec).is_file():
            raise FileNotFoundError(f"sandbox-exec is not available: "
                                    f"{sandbox_exec}")
        self.sandbox_exec = sandbox_exec
        self.python = os.path.realpath(python or sys.executable)
        self.prefix = python_prefix(self.python)
        self.libraries = (libraries or library_root()).resolve()

    def profile(self, packages: Path, temp: Path,
                directories: Sequence[Path]) -> str:
        reads = [*SYSTEM_READS, self.prefix, self.libraries, NAIM_SKILL,
                 packages, *directories]
        lines = [f"  (subpath {_text(path)})" for path in reads]
        lines += [f"  (literal {_text(path)})" for path in LITERAL_READS]
        # Metadata in the home folder: the read folders, the temporary
        # folder and the parents on their paths.
        metadata = {Path(path) for path in [*reads, temp]}
        parents = {parent for path in metadata for parent in path.parents}
        rules = [f"  (subpath {_text(path)})" for path in sorted(metadata)]
        rules += [f"  (literal {_text(path)})" for path in sorted(parents)]
        return PROFILE.format(python=_text(self.python),
                              reads="\n".join(lines),
                              home=_text(Path.home().resolve()),
                              metadata="\n".join(rules), temp=_text(temp))

    def start(self, packages: Sequence[PackageMount], memory_mb: int,
              timeout_ms: int) -> Launched:
        # Seatbelt checks real paths: /var/folders is a link to
        # /private/var/folders.
        call = Path(tempfile.mkdtemp(prefix="naim-skill-")).resolve()
        root, temp = call / "packages", call / "tmp"
        try:
            root.mkdir()
            temp.mkdir()
            link_packages(root, packages)
            (root / "naim_skill").symlink_to(NAIM_SKILL,
                                             target_is_directory=True)
            profile = self.profile(
                root, temp,
                [package.directory.resolve() for package in packages])
            code = boot_code([str(root), str(self.libraries)], file_limits())
            process = _popen(
                [self.sandbox_exec, "-p", profile, self.python, *PYTHON_FLAGS,
                 "-c", code],
                {**ENVIRONMENT, "HOME": str(temp), "TMPDIR": str(temp)},
                cwd=str(temp))
        except BaseException:
            shutil.rmtree(call, ignore_errors=True)
            raise
        watch = _MemoryWatch(
            process, (memory_mb + INTERPRETER_MEMORY_MB) * 1024 * 1024)

        def cleanup() -> None:
            watch.stop()
            shutil.rmtree(call, ignore_errors=True)

        return Launched(process, str(root), [str(root)], cleanup=cleanup,
                        limit_error=lambda: "memory_limit" if watch.hit
                        else "")

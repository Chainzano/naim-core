"""Process launchers for skill programs.

`BubblewrapLauncher` is the production launcher. It follows the flags of the
execution sandbox in `runtime/execution/src/linux_sandbox.cpp`: no network,
no capabilities, no nested user namespaces, a read-only system and a private
temporary folder. In a plane it also loads the seccomp filter of
`seccomp_filter.py` and puts each program into its own cgroup with the call
limits (`cgroups.py`). `UnsandboxedLauncher` has no isolation. Use it only in
tests on machines without bubblewrap.
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Protocol

from .cgroups import CgroupManager
from .seccomp_filter import filter_fd

RUNNER_ROOT = Path(__file__).resolve().parent.parent
# The program process sets its own limits before it imports skill code. Soft
# and hard limits are equal, so the program cannot raise them again. A limit
# in the process itself avoids `preexec_fn`, which is not safe with threads.
BOOT = (
    "import resource, sys\n"
    "for name, value in {limits!r}:\n"
    "    resource.setrlimit(getattr(resource, name), (value, value))\n"
    "sys.path.insert(0, {root!r})\n"
    "from naim_skill._child import main\n"
    "main()\n")
# The process waits for one line on stdin before it starts bubblewrap. In
# this time the launcher moves it into the call cgroup, so bubblewrap and the
# program start in the cgroup. The shell reads stdin one byte at a time, so
# the protocol lines after the start line stay for the program.
START_BARRIER = ("/bin/sh", "-c", 'read -r _ && exec "$@"', "naim-skill-start")
# No user site folder and no script folder on the path. The flags keep the
# PYTHON* variables: the launcher sets the whole environment itself, and
# `-I` would ignore PYTHONHASHSEED.
PYTHON_FLAGS = ("-s", "-P")
FILE_SIZE_LIMIT = 64 * 1024 * 1024
OPEN_FILES_LIMIT = 256
ENVIRONMENT = {
    "HOME": "/tmp",
    "LANG": "C.UTF-8",
    "MKL_NUM_THREADS": "1",
    "OMP_NUM_THREADS": "1",
    "OPENBLAS_NUM_THREADS": "1",
    "PYTHONDONTWRITEBYTECODE": "1",
    # A fixed hash seed keeps the order of sets the same in each replay.
    "PYTHONHASHSEED": "0",
    "PYTHONIOENCODING": "utf-8",
    "PYTHONUNBUFFERED": "1",
}


@dataclass(frozen=True)
class PackageMount:
    """One skill package: its import name and its folder on the host."""

    name: str
    directory: Path


@dataclass
class Launched:
    process: subprocess.Popen[bytes]
    package_root: str
    paths: list[str]
    cleanup: Callable[[], None] = field(default=lambda: None)
    # The task error of a limit that stopped the program, or "".
    limit_error: Callable[[], str] = field(default=lambda: "")


class Launcher(Protocol):
    def start(self, packages: Sequence[PackageMount],
              memory_mb: int) -> Launched:
        """Start the program process with pipes for stdin, stdout, stderr."""


def boot_code(root: str, memory_mb: int, process_limits: bool) -> str:
    """Return the start code of the program process with its limits.

    `process_limits` adds the memory and process count limits. Only Linux
    applies them reliably to Python.
    """
    limits = [("RLIMIT_CORE", 0), ("RLIMIT_FSIZE", FILE_SIZE_LIMIT),
              ("RLIMIT_NOFILE", OPEN_FILES_LIMIT)]
    if process_limits:
        # No new processes or threads: a skill program needs neither.
        limits += [("RLIMIT_AS", memory_mb * 1024 * 1024),
                   ("RLIMIT_NPROC", 0)]
    return BOOT.format(limits=limits, root=root)


def _popen(arguments: Sequence[str], environment: dict[str, str],
           cwd: str | None = None,
           pass_fds: Sequence[int] = ()) -> subprocess.Popen[bytes]:
    return subprocess.Popen(
        arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, close_fds=True, start_new_session=True,
        env=environment, cwd=cwd, pass_fds=tuple(pass_fds))


class BubblewrapLauncher:
    """Runs a skill program in bubblewrap."""

    PACKAGE_ROOT = "/opt/naim-skill-packages"
    RUNNER_MOUNT = "/opt/naim-skill"
    ENVIRONMENT_MOUNT = "/opt/naim-skill-env"

    def __init__(self, bwrap: str = "bwrap", python: str | None = None,
                 tmp_size_mb: int = 64, *,
                 seccomp_filter: bytes | None = None,
                 cgroups: CgroupManager | None = None) -> None:
        found = shutil.which(bwrap)
        if not found:
            raise FileNotFoundError(f"bubblewrap is not available: {bwrap}")
        self.bwrap = found
        self.tmp_size_mb = tmp_size_mb
        self.seccomp_filter = seccomp_filter
        self.cgroups = cgroups
        host_python = Path(python or sys.executable)
        self.python = str(host_python)
        self._python_mounts: list[str] = []
        base = Path(sys.base_prefix)
        if not base.resolve().is_relative_to("/usr"):
            # The interpreter of a virtual environment points to this path.
            self._python_mounts += ["--ro-bind", str(base), str(base)]
        prefix = Path(sys.prefix)
        if prefix != base and host_python.is_relative_to(prefix):
            # A virtual environment keeps the pinned libraries. It gets a
            # fixed path, so that its host folder stays out of /tmp.
            self._python_mounts += ["--ro-bind", str(prefix),
                                    self.ENVIRONMENT_MOUNT]
            self.python = str(Path(self.ENVIRONMENT_MOUNT)
                              / host_python.relative_to(prefix))

    def _system_mounts(self) -> list[str]:
        arguments: list[str] = []
        for top in ("/usr", "/bin", "/sbin", "/lib", "/lib32", "/lib64"):
            path = Path(top)
            if path.is_symlink():
                arguments += ["--symlink", os.readlink(top), top]
            elif path.is_dir():
                arguments += ["--ro-bind", top, top]
        if Path("/etc/ld.so.cache").is_file():
            arguments += ["--ro-bind", "/etc/ld.so.cache", "/etc/ld.so.cache"]
        return arguments + self._python_mounts

    def start(self, packages: Sequence[PackageMount],
              memory_mb: int) -> Launched:
        arguments = [
            self.bwrap, "--unshare-all", "--unshare-user", "--disable-userns",
            "--assert-userns-disabled", "--die-with-parent", "--new-session",
            "--cap-drop", "ALL", "--proc", "/proc", "--dev", "/dev",
            "--size", str(self.tmp_size_mb * 1024 * 1024), "--tmpfs", "/tmp",
            *self._system_mounts(),
            "--ro-bind", str(RUNNER_ROOT / "naim_skill"),
            f"{self.RUNNER_MOUNT}/naim_skill",
        ]
        for package in packages:
            arguments += ["--ro-bind", str(package.directory.resolve()),
                          f"{self.PACKAGE_ROOT}/skills/{package.name}"]
        arguments += ["--chdir", "/tmp", "--clearenv"]
        for name, value in ENVIRONMENT.items():
            arguments += ["--setenv", name, value]
        seccomp_fd = None
        if self.seccomp_filter is not None:
            seccomp_fd = filter_fd(self.seccomp_filter)
            arguments += ["--seccomp", str(seccomp_fd)]
        arguments += ["--", self.python, *PYTHON_FLAGS, "-c",
                      boot_code(self.RUNNER_MOUNT, memory_mb, True)]
        try:
            if self.cgroups is None or not self.cgroups.ready:
                process = _popen(arguments, {}, pass_fds=_fds(seccomp_fd))
                return Launched(process, self.PACKAGE_ROOT,
                                [self.PACKAGE_ROOT])
            return self._start_in_cgroup(arguments, memory_mb, seccomp_fd)
        finally:
            if seccomp_fd is not None:
                os.close(seccomp_fd)

    def _start_in_cgroup(self, arguments: list[str], memory_mb: int,
                         seccomp_fd: int | None) -> Launched:
        call = self.cgroups.create_call(memory_mb)
        try:
            process = _popen([*START_BARRIER, *arguments], {},
                             pass_fds=_fds(seccomp_fd))
        except BaseException:
            call.remove()
            raise
        try:
            call.attach(process.pid)
            process.stdin.write(b"\n")
            process.stdin.flush()
        except BaseException:
            process.kill()
            process.communicate()
            call.remove()
            raise
        return Launched(
            process, self.PACKAGE_ROOT, [self.PACKAGE_ROOT],
            cleanup=call.remove,
            limit_error=lambda: "memory_limit" if call.memory_limit_hit()
            else "")


def _fds(descriptor: int | None) -> tuple[int, ...]:
    return () if descriptor is None else (descriptor,)


class UnsandboxedLauncher:
    """Runs a skill program without isolation. Only for tests."""

    def start(self, packages: Sequence[PackageMount],
              memory_mb: int) -> Launched:
        root = Path(tempfile.mkdtemp(prefix="naim-skill-"))
        (root / "skills").mkdir()
        for package in packages:
            (root / "skills" / package.name).symlink_to(
                package.directory.resolve(), target_is_directory=True)
        code = boot_code(str(RUNNER_ROOT), memory_mb,
                         sys.platform.startswith("linux"))
        process = _popen([sys.executable, *PYTHON_FLAGS, "-c", code],
                         {**ENVIRONMENT, "HOME": str(root)}, cwd=str(root))
        return Launched(process, str(root), [str(root)],
                        cleanup=lambda: shutil.rmtree(root, ignore_errors=True))

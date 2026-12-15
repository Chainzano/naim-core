"""Process launchers for skill programs.

`BubblewrapLauncher` is the Linux launcher of the plane and of clients. It
follows the flags of the execution sandbox in
`runtime/execution/src/linux_sandbox.cpp`: no network, no capabilities, no
nested user namespaces, a read-only system and a private temporary folder.
It loads the seccomp filter of `seccomp_filter.py` when it has one, and in a
plane it puts each program into its own cgroup with the call limits
(`cgroups.py`). `SeatbeltLauncher` (macOS) and `AppContainerLauncher`
(Windows) are in their own modules. `UnsandboxedLauncher` has no isolation.
Use it only in tests on machines without a sandbox.

Every launcher starts Python with `-S -s -P`: no site packages, no user
folder and no script folder on the path. The start code puts only the
`naim_skill` folder and the folder of the pinned libraries on the path.
"""

from __future__ import annotations

import os
import shutil
import signal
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
NAIM_SKILL = RUNNER_ROOT / "naim_skill"
# The program process sets its own limits before it imports skill code. Soft
# and hard limits are equal, so the program cannot raise them again. A limit
# in the process itself avoids `preexec_fn`, which is not safe with threads.
BOOT = (
    "import sys\n"
    "sys.path[:0] = {paths!r}\n"
    "{limits}"
    "from naim_skill._child import main\n"
    "main()\n")
LIMITS = (
    "import resource\n"
    "for name, value in {limits!r}:\n"
    "    resource.setrlimit(getattr(resource, name), (value, value))\n")
# The process waits for one line on stdin before it starts bubblewrap. In
# this time the launcher moves it into the call cgroup, so bubblewrap and the
# program start in the cgroup. The shell reads stdin one byte at a time, so
# the protocol lines after the start line stay for the program.
START_BARRIER = ("/bin/sh", "-c", 'read -r _ && exec "$@"', "naim-skill-start")
# No user site folder and no script folder on the path. The flags keep the
# PYTHON* variables: the launcher sets the whole environment itself, and
# `-I` would ignore PYTHONHASHSEED.
PYTHON_FLAGS = ("-S", "-s", "-P")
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


def kill_process_group(process: subprocess.Popen[bytes]) -> None:
    """Stop the program and every process of its process group (POSIX).

    The group of a bubblewrap launch also holds the sandbox PID 1. When
    PID 1 ends, the kernel ends the rest of the sandbox PID namespace.
    """
    try:
        os.killpg(process.pid, signal.SIGKILL)
    except ProcessLookupError:
        pass


@dataclass
class Launched:
    process: subprocess.Popen[bytes]
    package_root: str
    paths: list[str]
    cleanup: Callable[[], None] = field(default=lambda: None)
    # The task error of a limit that stopped the program, or "".
    limit_error: Callable[[], str] = field(default=lambda: "")
    kill: Callable[[subprocess.Popen[bytes]], None] = kill_process_group


class Launcher(Protocol):
    # The name of the launcher for `naim_skill_runner info`.
    name: str
    # False when an exec stays in the sandbox and the sandbox does not
    # refuse it (bubblewrap).
    blocks_exec: bool

    def start(self, packages: Sequence[PackageMount], memory_mb: int,
              timeout_ms: int) -> Launched:
        """Start the program process with pipes for stdin, stdout, stderr."""


def library_root() -> Path:
    """Return the folder of the pinned skill libraries.

    It is the folder from which this runner imports `jsonschema`, one of the
    pinned libraries: the site packages of the plane virtual environment, or
    the library folder of a client runtime (`PYTHONPATH`).
    """
    import jsonschema
    return Path(jsonschema.__file__).resolve().parent.parent


def file_limits() -> list[tuple[str, int]]:
    """The resource limits of every POSIX program process."""
    return [("RLIMIT_CORE", 0), ("RLIMIT_FSIZE", FILE_SIZE_LIMIT),
            ("RLIMIT_NOFILE", OPEN_FILES_LIMIT)]


def process_limits(memory_mb: int) -> list[tuple[str, int]]:
    """The Linux limits: also memory and no new processes or threads.

    Only Linux applies them reliably to Python. A skill program needs no
    process and no thread.
    """
    return file_limits() + [("RLIMIT_AS", memory_mb * 1024 * 1024),
                            ("RLIMIT_NPROC", 0)]


def boot_code(paths: Sequence[str], limits: Sequence[tuple[str, int]]) -> str:
    """Return the start code of the program process.

    `paths` go to the front of the module path: the folder that holds
    `naim_skill` and the folder of the pinned libraries.
    """
    code = LIMITS.format(limits=list(limits)) if limits else ""
    return BOOT.format(paths=list(paths), limits=code)


def _popen(arguments: Sequence[str], environment: dict[str, str],
           cwd: str | None = None,
           pass_fds: Sequence[int] = ()) -> subprocess.Popen[bytes]:
    return subprocess.Popen(
        arguments, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
        stderr=subprocess.PIPE, close_fds=True, start_new_session=True,
        env=environment, cwd=cwd, pass_fds=tuple(pass_fds))


def python_prefix(python: str) -> Path:
    """Return `sys.base_prefix` of an interpreter: its standard library.

    It is not the parent of `bin/`: a link such as `~/.local/bin/python3`
    would give the whole `~/.local`.
    """
    if os.path.realpath(python) == os.path.realpath(sys.executable):
        return Path(sys.base_prefix).resolve()
    result = subprocess.run(
        [python, "-S", "-I", "-c", "import sys; print(sys.base_prefix)"],
        check=True, capture_output=True, text=True, timeout=30, env={})
    return Path(result.stdout.strip()).resolve()


class BubblewrapLauncher:
    """Runs a skill program in bubblewrap."""

    name = "bubblewrap"
    blocks_exec = False
    PACKAGE_ROOT = "/opt/naim-skill-packages"
    RUNNER_MOUNT = "/opt/naim-skill"
    LIBRARY_MOUNT = "/opt/naim-skill-libs"

    def __init__(self, bwrap: str = "bwrap", python: str | None = None,
                 tmp_size_mb: int = 64, *, libraries: Path | None = None,
                 seccomp_filter: bytes | None = None,
                 cgroups: CgroupManager | None = None) -> None:
        found = shutil.which(bwrap)
        if not found:
            raise FileNotFoundError(f"bubblewrap is not available: {bwrap}")
        self.bwrap = found
        self.tmp_size_mb = tmp_size_mb
        self.seccomp_filter = seccomp_filter
        self.cgroups = cgroups
        # The real interpreter, not the link of a virtual environment: with
        # -S the program needs only the standard library and the libraries.
        self.python = os.path.realpath(python or sys.executable)
        self._python_mounts = ["--ro-bind", str(libraries or library_root()),
                               self.LIBRARY_MOUNT]
        prefix = python_prefix(self.python)
        if not prefix.is_relative_to("/usr"):
            self._python_mounts += ["--ro-bind", str(prefix), str(prefix)]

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

    def start(self, packages: Sequence[PackageMount], memory_mb: int,
              timeout_ms: int) -> Launched:
        # No --new-session. `_popen` starts bubblewrap in a new session
        # without a controlling terminal, so the program has no terminal
        # for TIOCSTI. bubblewrap 0.12.0 calls setsid() in the sandbox
        # child before its PID 1 sets PR_SET_PDEATHSIG, and a group kill in
        # that window ended only the outer bubblewrap. Without the flag the
        # sandbox PID 1 stays in the launcher process group, so the group
        # kill reaches it (as `LinuxSandbox` in runtime/execution).
        arguments = [
            self.bwrap, "--unshare-all", "--unshare-user", "--disable-userns",
            "--assert-userns-disabled", "--die-with-parent",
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
                      boot_code([self.RUNNER_MOUNT, self.LIBRARY_MOUNT],
                                process_limits(memory_mb))]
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


def link_packages(root: Path, packages: Sequence[PackageMount]) -> None:
    """Make `root/skills/<name>` links to the package folders."""
    (root / "skills").mkdir()
    for package in packages:
        (root / "skills" / package.name).symlink_to(
            package.directory.resolve(), target_is_directory=True)


class UnsandboxedLauncher:
    """Runs a skill program without isolation. Only for tests."""

    name = "none"
    blocks_exec = False

    def start(self, packages: Sequence[PackageMount], memory_mb: int,
              timeout_ms: int) -> Launched:
        root = Path(tempfile.mkdtemp(prefix="naim-skill-"))
        link_packages(root, packages)
        limits = process_limits(memory_mb) \
            if sys.platform.startswith("linux") else file_limits()
        code = boot_code([str(RUNNER_ROOT), str(library_root())], limits)
        process = _popen([sys.executable, *PYTHON_FLAGS, "-c", code],
                         {**ENVIRONMENT, "HOME": str(root)}, cwd=str(root))
        return Launched(process, str(root), [str(root)],
                        cleanup=lambda: shutil.rmtree(root, ignore_errors=True))

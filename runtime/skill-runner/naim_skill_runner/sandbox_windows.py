"""Windows launcher of skill programs: a less privileged AppContainer.

The helper `naim-skill-sandbox.exe` of `runtime/execution` starts Python in
the AppContainer profile without capabilities (no network, no loopback) and
in a job object with the memory, time, process and UI limits of the call:

    naim-skill-sandbox --memory-mb N --cpu-ms T --temp DIR --ro DIR...
        --status FILE -- python.exe -S -s -P -c BOOT

The program gets read access only to the interpreter, the pinned libraries
and a copy of `naim_skill` and of the packages, and read and write access
only to the call temporary folder. The helper writes the status file
`{"exit": n, "limit": "memory_limit" | "timeout" | ""}`. Windows has no
symbolic links without a privilege, so the launcher copies the packages.

The helper gives the profile read access to the folders of the interpreter
and of the libraries. A folder that the user cannot change (for example in
Program Files) needs these access entries from the installer, because the
runner has no administrator rights at run time.
"""

from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
import tempfile
from collections.abc import Sequence
from pathlib import Path

from .cgroups import INTERPRETER_MEMORY_MB
from .sandbox import (ENVIRONMENT, NAIM_SKILL, PYTHON_FLAGS, Launched,
                      PackageMount, _popen, boot_code, library_root)

PROFILE = "Maglev.SkillExec"


def _limit(status: Path) -> str:
    try:
        value = json.loads(status.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return ""
    limit = value.get("limit") if isinstance(value, dict) else ""
    return limit if limit in ("memory_limit", "timeout") else ""


def base_python(python: Path) -> Path:
    """Return the base interpreter of a virtual environment interpreter.

    The python.exe of a virtual environment starts the base python.exe as a
    child process, which the job of the helper refuses; and its folder
    `Scripts` does not hold the standard library.
    """
    config = python.parent.parent / "pyvenv.cfg"
    if config.is_file():
        for line in config.read_text(encoding="utf-8").splitlines():
            key, _, value = line.partition("=")
            if key.strip() == "home":
                return Path(value.strip()) / python.name
    return python


def _kill(process: subprocess.Popen[bytes]) -> None:
    # The job of the helper stops the program when the helper ends.
    process.kill()


class AppContainerLauncher:
    """Runs a skill program in an AppContainer (Windows)."""

    name = "appcontainer"
    blocks_exec = True

    def __init__(self, helper: str | Path, python: str | None = None, *,
                 libraries: Path | None = None,
                 profile: str = PROFILE) -> None:
        self.helper = Path(helper).resolve()
        if not self.helper.is_file():
            raise FileNotFoundError(f"The sandbox helper is not available: "
                                    f"{helper}")
        self.python = base_python(Path(os.path.realpath(
            python or getattr(sys, "_base_executable", sys.executable))))
        self.libraries = (libraries or library_root()).resolve()
        self.profile = profile

    def start(self, packages: Sequence[PackageMount], memory_mb: int,
              timeout_ms: int) -> Launched:
        call = Path(tempfile.mkdtemp(prefix="naim-skill-")).resolve()
        root, temp, status = call / "packages", call / "tmp", call / "status"
        try:
            temp.mkdir()
            shutil.copytree(NAIM_SKILL, root / "naim_skill",
                            ignore=shutil.ignore_patterns("__pycache__"))
            for package in packages:
                shutil.copytree(package.directory, root / "skills" / package.name)
            code = boot_code([str(root), str(self.libraries)], [])
            arguments = [
                str(self.helper), "--profile", self.profile,
                "--memory-mb", str(memory_mb + INTERPRETER_MEMORY_MB),
                "--cpu-ms", str(timeout_ms), "--temp", str(temp),
                "--ro", str(root), "--ro", str(self.python.parent),
                "--ro", str(self.libraries), "--status", str(status), "--",
                str(self.python), *PYTHON_FLAGS, "-c", code]
            environment = {**ENVIRONMENT, "HOME": str(temp),
                           "SystemRoot": os.environ.get("SystemRoot",
                                                        r"C:\Windows")}
            process = _popen(arguments, environment, cwd=str(temp))
        except BaseException:
            shutil.rmtree(call, ignore_errors=True)
            raise
        return Launched(process, str(root), [str(root)],
                        cleanup=lambda: shutil.rmtree(call, ignore_errors=True),
                        limit_error=lambda: _limit(status), kill=_kill)

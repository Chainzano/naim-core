"""Choice of the launcher by name: `--launcher` and NAIM_SKILL_LAUNCHER."""

from __future__ import annotations

from pathlib import Path

from .sandbox import BubblewrapLauncher, Launcher, UnsandboxedLauncher

LAUNCHERS = ("bubblewrap", "seatbelt", "appcontainer", "none")


def make_launcher(name: str, *, libraries: Path | None = None,
                  seccomp: Path | None = None,
                  helper: Path | None = None) -> Launcher:
    """Return a launcher. `none` has no isolation and is only for tests.

    `seccomp` is a filter file of `naim_skill_runner seccomp`; bubblewrap of
    a client needs it, because a client has no libseccomp to build one.
    `helper` is `naim-skill-sandbox.exe` for appcontainer.
    """
    if name == "bubblewrap":
        if seccomp is None:
            raise ValueError("bubblewrap needs --seccomp FILE "
                             "(naim_skill_runner seccomp --arch ARCH)")
        return BubblewrapLauncher(libraries=libraries,
                                  seccomp_filter=seccomp.read_bytes())
    if name == "seatbelt":
        from .sandbox_macos import SeatbeltLauncher
        return SeatbeltLauncher(libraries=libraries)
    if name == "appcontainer":
        from .sandbox_windows import AppContainerLauncher
        if helper is None:
            raise ValueError("appcontainer needs the sandbox helper path")
        return AppContainerLauncher(helper, libraries=libraries)
    if name == "none":
        return UnsandboxedLauncher()
    raise ValueError(f"Unknown launcher {name}")

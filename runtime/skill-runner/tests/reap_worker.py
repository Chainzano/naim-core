"""Runs skill calls that end in each way and prints the zombie processes.

`test_reaping.py` starts this module in a child process. It runs the calls
with the launcher of the tests, waits for the child reaper and prints one JSON
line: the outcome of each call, the zombie children of this process and the
zombie children of the reaper. `--reaper parent` checks the parent (tini of
the entrypoint). `--reaper self` makes this process the child reaper, as the
service was when it was PID 1 of its container without an init process.
"""

from __future__ import annotations

import argparse
import ctypes
import json
import os
import tempfile
import time
from pathlib import Path

from naim_skill_runner import Limits, SkillPackage, SkillRunner

from .fixtures import ANY_INPUT, ANY_OUTPUT, launcher, single_skill

PR_SET_CHILD_SUBREAPER = 36
REAP_TIMEOUT = 5.0
# One call for each end of a program: a result, a task error, an exit, a
# runner timeout and a client operation (the runner stops the program).
CALLS = (
    ("completed", 'return {"done": True}', ("none",), 30000),
    ("task_error", 'raise ValueError("no data")', ("none",), 30000),
    ("program_exit", "import os\nos._exit(3)", ("none",), 30000),
    ("timeout", "while True:\n    pass", ("none",), 1500),
    ("suspended", 'ctx.files.read_text("g", "a.csv")\nreturn {}',
     ("read",), 30000),
)


def zombie_children(parent: int) -> list[int]:
    """Return the zombie processes whose parent is `parent`."""
    found = []
    for entry in Path("/proc").iterdir():
        if not entry.name.isdigit():
            continue
        try:
            stat = (entry / "stat").read_text(encoding="ascii",
                                              errors="replace")
        except OSError:
            continue
        # The command name can hold spaces; the fields follow the last ')'.
        fields = stat[stat.rindex(")") + 2:].split()
        if fields[0] == "Z" and int(fields[1]) == parent:
            found.append(int(entry.name))
    return found


def run_calls(root: Path) -> list[str]:
    runner = SkillRunner(launcher())
    outcomes = []
    for index, (name, body, effects, timeout_ms) in enumerate(CALLS):
        directory = root / f"probe-{index}"
        directory.mkdir()
        (directory / "skill.py").write_text(
            single_skill("probe", body, effects), encoding="utf-8")
        package = SkillPackage("probe", 1, "skill:TestSkill",
                               frozenset(effects), directory,
                               frozenset({"files"}))
        outcome = runner.run([package], {}, input_schema=ANY_INPUT,
                             output_schema=ANY_OUTPUT,
                             limits=Limits(timeout_ms=timeout_ms))
        status = outcome.status
        if outcome.result is not None:
            status += ":" + outcome.result["status"]
        if outcome.error:
            status += ":" + outcome.error.split(":")[0]
        outcomes.append(f"{name}={status}")
    return outcomes


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--reaper", choices=("parent", "self"),
                        required=True)
    options = parser.parse_args()
    if options.reaper == "self":
        libc = ctypes.CDLL(None, use_errno=True)
        if libc.prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0) != 0:
            raise OSError(ctypes.get_errno(), "PR_SET_CHILD_SUBREAPER failed")
        reaper = os.getpid()
    else:
        reaper = os.getppid()
    with tempfile.TemporaryDirectory(prefix="naim-skill-reap-") as folder:
        outcomes = run_calls(Path(folder))
    # The parent reaper gets SIGCHLD and waits in its own time. This
    # process as the reaper never waits, so there is nothing to wait for.
    deadline = time.monotonic() + REAP_TIMEOUT
    while (options.reaper == "parent" and zombie_children(reaper)
           and time.monotonic() < deadline):
        time.sleep(0.05)
    print(json.dumps({
        "outcomes": outcomes,
        "reaper": Path(f"/proc/{reaper}/comm").read_text().strip(),
        "reaperZombies": len(zombie_children(reaper)),
        "ownZombies": len(zombie_children(os.getpid())),
    }), flush=True)


if __name__ == "__main__":
    main()

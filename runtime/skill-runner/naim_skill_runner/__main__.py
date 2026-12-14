"""Command line of the skill executor.

    python3 -m naim_skill_runner check REQUEST.json
    python3 -m naim_skill_runner test [--launcher NAME] REQUEST.json
    python3 -m naim_skill_runner run [--launcher NAME] REQUEST.json
    python3 -m naim_skill_runner info [--launcher NAME]
    python3 -m naim_skill_runner seccomp --arch ARCH --out FILE
    python3 -m naim_skill_runner serve [--host HOST] [--port PORT]

`serve` starts the HTTP service for SkillsFactory and the plane skill runner,
see `server.py`. In a plane the container entrypoint (`entrypoint.sh`) starts
it in its own namespaces for the call cgroups.
REQUEST.json holds `chain` (versions from the root skill to the called skill:
`skillId`, `version`, `entrypoint`, `effects`, `ctxGroups`, `directory`) and
for `run` also `arguments`, `inputSchema`, `outputSchema`, `limits` and
`journal`. Use `-` to read the request from stdin. `run` has no backends, so
it stops at the first operation outside the executor and prints the pending
operation; the client does it and runs the call again with a longer journal.

A client starts the runner outside the sandbox:
`python3.13 -S -s -P -m naim_skill_runner run --launcher seatbelt -` with
`PYTHONPATH=<runner>:<libraries>`. The program process starts in the
sandbox. `--launcher` is `bubblewrap` (default; it needs `--seccomp FILE`,
a filter of `seccomp`), `seatbelt`, `appcontainer` (`--sandbox-helper` is
`naim-skill-sandbox.exe`) or `none` (no isolation, only tests). `--libs` is
the folder of the pinned libraries; the default is the folder of the
`jsonschema` of this runner. `info` prints the runtime, the launcher, whether
a seccomp filter is loaded and the self-test of the sandbox probes. `seccomp` exports the filter of an
architecture for clients without libseccomp.
"""

from __future__ import annotations

import argparse
import json
import platform
import sys
from pathlib import Path
from typing import Any

from .checks import check_package
from .launchers import LAUNCHERS, make_launcher
from .runner import (LIBRARIES, RUNTIME, JournalEntry, Limits, SkillPackage,
                     SkillRunner)
from .seccomp_filter import ARCHITECTURES, build_filter
from .self_test import self_test
from .server import serve


def _chain(request: dict[str, Any]) -> list[SkillPackage]:
    return [SkillPackage(skill_id=item["skillId"], version=item["version"],
                         entrypoint=item["entrypoint"],
                         effects=frozenset(item["effects"]),
                         directory=Path(item["directory"]),
                         ctx_groups=frozenset(item["ctxGroups"]),
                         egress=tuple(item.get("egress", [])))
            for item in request["chain"]]


def _print(value: Any) -> None:
    print(json.dumps(value, ensure_ascii=False, indent=2))


def main(argv: list[str] | None = None) -> int:
    arguments = sys.argv[1:] if argv is None else argv
    parser = argparse.ArgumentParser(prog="naim_skill_runner")
    commands = parser.add_subparsers(dest="command", required=True)
    serve_parser = commands.add_parser("serve")
    serve_parser.add_argument("--host", default="127.0.0.1")
    serve_parser.add_argument("--port", type=int, default=18130)
    seccomp_parser = commands.add_parser("seccomp")
    seccomp_parser.add_argument("--arch", required=True,
                                choices=sorted(ARCHITECTURES))
    seccomp_parser.add_argument("--out", required=True, type=Path)
    commands.add_parser("check").add_argument("request")
    for name in ("test", "run", "info"):
        command = commands.add_parser(name)
        command.add_argument("--launcher", default="bubblewrap",
                             choices=LAUNCHERS)
        command.add_argument("--libs", type=Path)
        command.add_argument("--seccomp", type=Path)
        command.add_argument("--sandbox-helper", type=Path)
        if name != "info":
            command.add_argument("request")
    options = parser.parse_args(arguments)
    if options.command == "serve":
        serve(options.host, options.port)
        return 0
    if options.command == "seccomp":
        options.out.write_bytes(build_filter(arch=options.arch))
        return 0
    if options.command != "check":
        launcher = make_launcher(options.launcher, libraries=options.libs,
                                 seccomp=options.seccomp,
                                 helper=options.sandbox_helper)
    if options.command == "info":
        report = self_test(launcher)
        _print({"runtime": RUNTIME, "python": platform.python_version(),
                "libs": LIBRARIES, "launcher": launcher.name,
                "seccomp": getattr(launcher, "seccomp_filter", None)
                is not None, "selfTest": report})
        return 0 if report["passed"] else 1
    source = sys.stdin if options.request == "-" else \
        open(options.request, encoding="utf-8")
    with source:
        request = json.load(source)
    chain = _chain(request)
    if options.command == "check":
        leaf = chain[-1]
        ancestors = tuple(package.skill_id for package in reversed(chain[:-1]))
        problems = check_package(leaf.directory, leaf.skill_id,
                                 leaf.entrypoint, ancestors, leaf.ctx_groups)
        _print({"passed": not problems,
                "problems": [p.to_json() for p in problems]})
        return 0 if not problems else 1
    runner = SkillRunner(launcher)
    limits = Limits.from_json(request.get("limits", {}))
    if options.command == "test":
        report = runner.run_tests(chain, limits)
        _print(report.to_json())
        return 0 if report.passed else 1
    outcome = runner.run(
        chain, request.get("arguments", {}),
        input_schema=request["inputSchema"],
        output_schema=request["outputSchema"], limits=limits,
        journal=[JournalEntry.from_json(item)
                 for item in request.get("journal", [])])
    _print(outcome.to_json())
    return 0 if outcome.status != "failed" else 1


if __name__ == "__main__":
    sys.exit(main())

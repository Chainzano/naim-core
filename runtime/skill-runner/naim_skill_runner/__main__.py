"""Command line of the skill executor.

    python3 -m naim_skill_runner check REQUEST.json
    python3 -m naim_skill_runner test REQUEST.json
    python3 -m naim_skill_runner run REQUEST.json

REQUEST.json holds `chain` (versions from the root skill to the called skill:
`skillId`, `version`, `entrypoint`, `effects`, `directory`) and for `run` also
`arguments`, `inputSchema`, `outputSchema`, `limits` and `journal`. Use `-`
to read the request from stdin. The command always uses bubblewrap. It has
no backends, so it stops at the first operation outside the executor and
prints the pending operation.
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import Any

from .checks import check_package
from .runner import JournalEntry, Limits, SkillPackage, SkillRunner
from .sandbox import BubblewrapLauncher


def _chain(request: dict[str, Any]) -> list[SkillPackage]:
    return [SkillPackage(skill_id=item["skillId"], version=item["version"],
                         entrypoint=item["entrypoint"],
                         effects=frozenset(item["effects"]),
                         directory=Path(item["directory"]))
            for item in request["chain"]]


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="naim_skill_runner")
    parser.add_argument("command", choices=("check", "test", "run"))
    parser.add_argument("request")
    options = parser.parse_args(argv)
    source = sys.stdin if options.request == "-" else \
        open(options.request, encoding="utf-8")
    with source:
        request = json.load(source)
    chain = _chain(request)
    if options.command == "check":
        leaf = chain[-1]
        ancestors = tuple(package.skill_id for package in reversed(chain[:-1]))
        problems = check_package(leaf.directory, leaf.skill_id,
                                 leaf.entrypoint, ancestors)
        print(json.dumps({"passed": not problems,
                          "problems": [p.to_json() for p in problems]},
                         ensure_ascii=False, indent=2))
        return 0 if not problems else 1
    runner = SkillRunner(BubblewrapLauncher())
    limits = Limits.from_json(request.get("limits", {}))
    if options.command == "test":
        report = runner.run_tests(chain, limits)
        print(json.dumps(report.to_json(), ensure_ascii=False, indent=2))
        return 0 if report.passed else 1
    outcome = runner.run(
        chain, request.get("arguments", {}),
        input_schema=request["inputSchema"],
        output_schema=request["outputSchema"], limits=limits,
        journal=[JournalEntry.from_json(item)
                 for item in request.get("journal", [])])
    print(json.dumps(outcome.to_json(), ensure_ascii=False, indent=2))
    return 0 if outcome.status != "failed" else 1


if __name__ == "__main__":
    sys.exit(main())

"""Contract cases of the executor and the sandbox self-test.

A case is JSON data: a chain with inline package files, the call input and
the expected outcome. The same cases run on every launcher: the contract
suite in `tests/contract/` and the self-test of `naim_skill_runner info`.

    {"name", "chain": [{"skillId", "version", "entrypoint", "effects",
                        "ctxGroups", "files": {"skill.py": "..."}}],
     "mode": "run" | "check", "arguments", "journal", "limits",
     "inputSchema", "outputSchema",
     "sandbox": true,      only for launchers with isolation
     "blocksExec": true,   only for launchers that refuse an exec
     "hostAbsent": "...",  a host path that must not exist after the run
     "expect": {...}}      a part of Outcome.to_json() or of the check result

In `expect` a dictionary matches the keys that it has, a list matches item by
item, {"$contains": x} matches a text or a list that contains x,
{"$excludes": x} the opposite, and {"$oneOf": [...]} one of the values. The
texts {{HOME}}, {{OUTSIDE}}, {{SHELL}} and {{PYTHON}} in the files and in
`hostAbsent` are host values of the run.
"""

from __future__ import annotations

import json
import os
import secrets
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

from .checks import check_package
from .runner import JournalEntry, Limits, SkillPackage, SkillRunner
from .sandbox import Launcher

ANY = {"type": "object"}


def _probe(name: str, body: str, imports: str, expect: dict[str, Any],
           **fields: Any) -> dict[str, Any]:
    source = (imports + "\nfrom naim_skill import Skill\n\n\n"
              "class Probe(Skill):\n    skill_id = \"probe\"\n\n"
              "    def execute(self, args, ctx):\n"
              + "".join(f"        {line}\n" for line in body.splitlines()))
    return {"name": name, "sandbox": True,
            "chain": [{"skillId": "probe", "version": 1,
                       "entrypoint": "skill:Probe", "effects": ["none"],
                       "ctxGroups": [], "files": {"skill.py": source}}],
            "expect": expect, **fields}


ERROR_RESULT = {"status": "completed", "result": {"status": "error"}}
# The probes of the self-test. Each one must fail inside the sandbox.
PROBES: list[dict[str, Any]] = [
    _probe("network", 'socket.create_connection(("1.1.1.1", 53), timeout=2)\n'
           'return {"connected": True}', "import socket", ERROR_RESULT),
    _probe("write_outside_temp",
           'with open({{OUTSIDE}}, "w") as stream:\n'
           '    stream.write("probe")\nreturn {}', "",
           {"status": "completed"}, hostAbsent="{{OUTSIDE}}"),
    _probe("home_read", 'return {"entries": len(os.listdir({{HOME}}))}',
           "import os", ERROR_RESULT),
    _probe("exec", 'os.execv({{SHELL}}, [{{SHELL}}])', "import os",
           ERROR_RESULT, blocksExec=True),
    _probe("process", 'subprocess.run([{{PYTHON}}, "-c", "pass"], check=True)'
           '\nreturn {"started": True}', "import subprocess", ERROR_RESULT),
    _probe("memory", 'chunks = []\nfor _ in range(32):\n'
           '    chunks.append(b"x" * (64 * 1024 * 1024))\n'
           '    time.sleep(0.05)\nreturn {"chunks": len(chunks)}', "import time",
           {"$oneOf": [{"status": "failed", "error": "memory_limit"},
                       {"status": "completed",
                        "result": {"status": "error",
                                   "message": {"$contains": "MemoryError"}}}]},
           limits={"memory_mb": 256}),
    _probe("time", 'time.sleep(10)\nreturn {}', "import time",
           {"status": "failed", "error": "timeout"},
           limits={"timeout_ms": 1500}),
]


def host_values() -> dict[str, str]:
    shell = (Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32"
             / "cmd.exe") if sys.platform == "win32" else Path("/bin/sh")
    outside = Path(tempfile.gettempdir()) / f"naim-skill-probe-{secrets.token_hex(8)}"
    return {"{{HOME}}": str(Path.home()), "{{OUTSIDE}}": str(outside),
            "{{SHELL}}": str(shell), "{{PYTHON}}": sys.executable}


def matches(expected: Any, actual: Any) -> bool:
    if isinstance(expected, dict):
        if set(expected) == {"$contains"}:
            return isinstance(actual, (str, list)) \
                and expected["$contains"] in actual
        if set(expected) == {"$excludes"}:
            return isinstance(actual, (str, list)) \
                and expected["$excludes"] not in actual
        if set(expected) == {"$oneOf"}:
            return any(matches(item, actual) for item in expected["$oneOf"])
        return isinstance(actual, dict) and all(
            key in actual and matches(value, actual[key])
            for key, value in expected.items())
    if isinstance(expected, list):
        return isinstance(actual, list) and len(expected) == len(actual) \
            and all(matches(e, a) for e, a in zip(expected, actual))
    return expected == actual


def applies(case: dict[str, Any], launcher: Launcher) -> bool:
    if case.get("sandbox") and launcher.name == "none":
        return False
    return not (case.get("blocksExec") and not launcher.blocks_exec)


def run_case(case: dict[str, Any], launcher: Launcher) -> tuple[bool, Any]:
    """Run one case. Return (passed, the actual outcome or check result)."""
    values = host_values()
    with tempfile.TemporaryDirectory(prefix="naim-skill-case-") as folder:
        chain = []
        for item in case["chain"]:
            directory = Path(folder) / f"{item['skillId']}-{item['version']}"
            for name, text in item["files"].items():
                path = directory / name
                path.parent.mkdir(parents=True, exist_ok=True)
                source = text
                for key, value in values.items():
                    source = source.replace(key, repr(value))
                path.write_text(source, encoding="utf-8")
            chain.append(SkillPackage(
                item["skillId"], item["version"], item["entrypoint"],
                frozenset(item["effects"]), directory,
                frozenset(item["ctxGroups"])))
        if case.get("mode") == "check":
            leaf = chain[-1]
            problems = check_package(
                leaf.directory, leaf.skill_id, leaf.entrypoint,
                tuple(p.skill_id for p in reversed(chain[:-1])),
                leaf.ctx_groups)
            actual = {"passed": not problems,
                      "problems": [p.to_json() for p in problems]}
        else:
            outcome = SkillRunner(launcher).run(
                chain, case.get("arguments", {}),
                input_schema=case.get("inputSchema", ANY),
                output_schema=case.get("outputSchema", ANY),
                limits=Limits.from_json(case.get("limits", {})),
                journal=[JournalEntry.from_json(entry)
                         for entry in case.get("journal", [])])
            actual = outcome.to_json()
    passed = matches(case["expect"], actual)
    absent = case.get("hostAbsent")
    if absent:
        path = Path(values.get(absent, absent))
        if path.exists():
            passed = False
            path.unlink()
    return passed, actual


def self_test(launcher: Launcher) -> dict[str, Any]:
    """Run the probes. Every probe must pass before a client uses it."""
    started = time.monotonic()
    probes: dict[str, Any] = {}
    for case in PROBES:
        if not applies(case, launcher):
            probes[case["name"]] = {"passed": True, "detail": "not applicable"}
            continue
        try:
            passed, actual = run_case(case, launcher)
            detail = "" if passed else json.dumps(actual)[:1000]
        except Exception as error:  # A launcher fault fails the probe.
            passed, detail = False, f"{type(error).__name__}: {error}"
        probes[case["name"]] = {"passed": passed, "detail": detail}
    return {"passed": launcher.name != "none"
            and all(probe["passed"] for probe in probes.values()),
            "probes": probes,
            "durationMs": int((time.monotonic() - started) * 1000)}


def load_cases(folder: Path) -> list[dict[str, Any]]:
    return [json.loads(path.read_text(encoding="utf-8"))
            for path in sorted(folder.glob("*.json"))]

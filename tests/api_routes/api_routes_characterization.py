#!/usr/bin/env python3
"""Route-level characterization of the HTTP API of the controller.

The suite starts the real naim-controller on a new database, sends the steps of
one route group and compares the answers with golden/<group>.jsonl: the status
code, the JSON shape (keys and value types) and, for an error, its text.

To write the golden file again, use --update. Do this only when a change of the
API behavior is intended. README.md lists the routes that need a live runtime.
"""

import argparse
import difflib
import importlib
import json
from pathlib import Path
import sys
import tempfile

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))

from controller_fixture import ControllerFixture  # noqa: E402
from route_recorder import RouteRecorder  # noqa: E402


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--controller", required=True)
    parser.add_argument("--group", required=True)
    parser.add_argument("--update", action="store_true")
    options = parser.parse_args()

    steps = importlib.import_module("groups." + options.group).steps()
    with tempfile.TemporaryDirectory(prefix="naim-api-routes-") as work:
        with ControllerFixture(options.controller, work) as controller:
            try:
                records = RouteRecorder(controller).run(steps)
            except Exception:
                print(controller.log_path.read_text()[-4000:], file=sys.stderr)
                raise
    lines = [json.dumps(record, ensure_ascii=False) + "\n" for record in records]

    golden = ROOT / "golden" / (options.group + ".jsonl")
    if options.update:
        golden.parent.mkdir(exist_ok=True)
        golden.write_text("".join(lines), encoding="utf-8", newline="\n")
        print(f"wrote {len(lines)} steps to {golden}")
        return 0
    expected = golden.read_text(encoding="utf-8").splitlines(keepends=True)
    if lines == expected:
        print(f"{options.group}: {len(lines)} steps match")
        return 0
    sys.stdout.writelines(difflib.unified_diff(expected, lines, "golden", "actual", n=0))
    return 1


if __name__ == "__main__":
    sys.exit(main())

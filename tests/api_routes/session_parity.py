"""Compare the same HTTP operations after Web and CLI sign-in."""
import argparse
from dataclasses import replace
from importlib import import_module
from tempfile import TemporaryDirectory

from controller_fixture import ControllerFixture, SIGNED_IN
from route_recorder import RouteRecorder


def compare(binary, group):
    steps = [step for step in import_module("groups." + group).steps()
             if step.name == "matrix" and step.caller in SIGNED_IN]
    if not steps:
        raise AssertionError(f"{group} has no session pairs")
    with TemporaryDirectory() as first, TemporaryDirectory() as second:
        with ControllerFixture(binary, first) as web, ControllerFixture(binary, second) as cli:
            browser = RouteRecorder(web)
            console = RouteRecorder(cli)
            for step in steps:
                expected, = browser.run([step])
                actual, = console.run([replace(step, caller=step.caller + "-console")])
                for field in ("status", "shape", "error", "type"):
                    if expected.get(field) != actual.get(field):
                        raise AssertionError(
                            f"{group} {step.caller} {step.method} {step.path} {field}: "
                            f"{expected.get(field)} != {actual.get(field)}")
    print(f"{group}: {len(steps)} session pairs match", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--controller", required=True)
    parser.add_argument("--group", required=True)
    args = parser.parse_args()
    compare(args.controller, args.group)

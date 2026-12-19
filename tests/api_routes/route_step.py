"""The requests of a route group."""

from dataclasses import dataclass, field

METHODS = ("GET", "POST", "PUT", "PATCH", "DELETE")
CALLERS = ("", "viewer", "reader-key", "admin")


@dataclass
class Step:
    """One request with a checked purpose. `capture` maps a name to a path in
    the JSON answer; later steps use it as {name}. {now} is the current time
    and {repo} is the source folder."""
    name: str
    caller: str
    method: str
    path: str
    body: object = ""
    headers: dict = field(default_factory=dict)
    capture: dict = field(default_factory=dict)
    stream: bool = False


def nested(levels):
    """A JSON body with lists in lists. The limit of the controller is 128 levels."""
    return "[" * levels + "]" * levels


def matrix(path, callers=CALLERS, methods=METHODS, stream=False):
    """Every method of `path` for each caller with an empty object, then an
    invalid body, a trailing slash and HEAD for the last caller."""
    steps = []
    last = callers[-1]
    for method in methods:
        body = "" if method == "GET" else "{}"
        steps += [Step("matrix", caller, method, path, body, stream=stream)
                  for caller in callers]
    steps += [Step("invalid body", last, method, path, "{bad")
              for method in methods if method not in ("GET", "DELETE")]
    steps += [Step("trailing slash", last, method, path + "/", "" if method == "GET" else "{}")
              for method in ("GET", "POST") if method in methods]
    steps.append(Step("head", last, "HEAD", path))
    return steps

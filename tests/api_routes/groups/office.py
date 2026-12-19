"""The office of a plane and its reflection tools, without a running office."""

from groups.planes import PLANE_CALLERS, create_plane
from route_step import Step, matrix

CHANGE_CALLERS = ("", "viewer", "plane-key", "reader-key", "writer-key", "admin")
OFFICE = {
    "limits": {"max_agents": 4, "max_active_workers": 2},
    "tools": {"file_delete": {"effect": "dangerous"}, "search": {"effect": "read"}},
    "roles": [{"name": "operator", "prompt": "Run actions.", "tools": ["file_delete"]}],
}


def plane_steps(plane):
    root = "/api/v1/planes/" + plane
    result = []
    for path in ("", "/events", "/stream", "/state", "/roles", "/tasks", "/tasks/ghost",
                 "/goals", "/goals/ghost", "/goals/ghost/stop", "/goals/ghost/answer",
                 "/goals/ghost/cancel", "/approvals/ghost", "/policy", "/nested//path"):
        result += matrix(root + "/office" + path, PLANE_CALLERS, stream=True)
    for path in ("/reflection", "/reflection/tools", "/reflection/unknown"):
        result += matrix(root + path, PLANE_CALLERS)
    return result


def change_steps():
    """The changes of the office in the desired state."""
    rule, order = (f"/api/v1/planes/demo/{part}" for part in ("office-policy/allow",
                                                              "office-workorder"))
    result = []
    for plane in ("ghost", "demo"):
        for path in ("office-policy", "office-policy/allow", "office-workorder"):
            result += matrix(f"/api/v1/planes/{plane}/{path}", CHANGE_CALLERS)
    result.append(Step("describe the office", "admin", "PATCH", "/api/v1/planes/demo",
                       {"patch": {"office": OFFICE}}))
    result += [Step(name, caller, "POST", rule, {"tool": tool, "arguments": {"path": paths}})
               for name, caller, tool, paths in (
                   ("add a rule", "writer-key", "file_delete", ["/b", "/a"]),
                   ("add the same rule", "admin", "file_delete", ["/a", "/b"]),
                   ("add a rule for a read", "admin", "search", ["/a"]),
                   ("add a wrong rule", "admin", "file_delete", "/a"))]
    result += [Step(name, caller, "PUT", order, body) for name, caller, body in (
        ("set the agents", "writer-key", {"agents": {"operator": 2}}),
        ("set the same agents", "admin", {"agents": {"operator": 2}}),
        ("too many agents", "admin", {"agents": {"operator": 5}}),
        ("a role of a stopped office", "admin", {"agents": {"writer": 1}}),
        ("an unknown field", "admin", {"roles": []}))]
    result.append(Step("read the plane", "admin", "GET", "/api/v1/planes/demo"))
    return result


def steps():
    return plane_steps("ghost") + create_plane() + plane_steps("demo") + change_steps()

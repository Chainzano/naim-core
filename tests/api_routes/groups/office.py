"""The office of a plane and its reflection tools, without a running office."""

from groups.planes import PLANE_CALLERS, create_plane
from route_step import matrix


def plane_steps(plane):
    root = "/api/v1/planes/" + plane
    result = []
    for path in ("", "/events", "/stream", "/state", "/roles", "/tasks", "/tasks/ghost",
                 "/goals", "/goals/ghost", "/goals/ghost/stop", "/approvals/ghost",
                 "/policy", "/nested//path"):
        result += matrix(root + "/office" + path, PLANE_CALLERS, stream=True)
    for path in ("/reflection", "/reflection/tools", "/reflection/unknown"):
        result += matrix(root + path, PLANE_CALLERS)
    return result


def steps():
    return plane_steps("ghost") + create_plane() + plane_steps("demo")

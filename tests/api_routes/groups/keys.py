"""MCP transport, access keys and email notifications."""

from controller_fixture import NODE
from groups.planes import PLANE, create_plane
from route_step import Step, matrix, nested

PERSONAL = {"Origin": "http://naim.test"}
KEY = {"name": "assistant", "model": "any", "enabled": True, "revoked": False,
       "expires_at_unix": 0, "gpu_limit_hours": 1, "model_delete": "none",
       "permissions": {"system": {"read": True, "manage": False},
                       "planes": {"read": True, "manage": False}}}

ISSUED = "bearer:{secret}"


# The MCP endpoint accepts only the hosts of the configured address and of this
# computer.
LOCAL = {"Host": "127.0.0.1"}


def mcp(name, caller, method, params=None, **headers):
    message = {"jsonrpc": "2.0", "id": 1, "method": method, "params": params or {}}
    return Step(name, caller, "POST", "/mcp", message, {**LOCAL, **headers})


def call(name, caller, tool, operation=None, **fields):
    arguments = {**({"operation": operation} if operation else {}), **fields}
    return mcp(name, caller, "tools/call", {"name": tool, "arguments": arguments})


def grant(*read, manage=()):
    return {**KEY, "permissions": {
        **{module: {"read": True, "manage": False} for module in read},
        **{module: {"read": True, "manage": True} for module in manage}}}


def module_steps():
    """An MCP call goes through the router to the handler of each module."""
    admin, user, reader = "bearer:{admin_secret}", "bearer:{user_secret}", "bearer:{read_secret}"
    demo = {"id": "demo"}
    chat = {"messages": [{"role": "user", "content": "Hello"}]}
    allow = {"office": {"tools": {"publish": {"effect": "dangerous"}},
                        "policies": {"dangerous": {"allow": [{"tool": "publish"}]}}}}

    def change(name, caller, operation, **arguments):
        change.count += 1
        return call(name, caller, "naim_apply", operation, arguments=arguments,
                    request_id="change-" + str(change.count))
    change.count = 0

    def read(name, caller, operation, **arguments):
        return call(name, caller, "naim_read", operation, arguments=arguments)

    return create_plane() + [
        Step("issue a key with all new modules", "admin", "POST", "/api/v1/mcp/keys",
             grant("notifications", manage=("campus", "chat", "delegation", "knowledge-service",
                                            "nodes", "planes", "scheduler")),
             PERSONAL, {"admin_secret": "secret"}),
        Step("issue a key of a user", "viewer", "POST", "/api/v1/mcp/keys",
             grant("campus", "nodes", "scheduler", manage=("chat", "delegation")),
             PERSONAL, {"user_secret": "secret"}),
        Step("issue a read key", "admin", "POST", "/api/v1/mcp/keys",
             grant("campus", "chat", "delegation", "nodes", "scheduler"),
             PERSONAL, {"read_secret": "secret"}),
        Step("a user cannot give the change right for nodes", "viewer", "POST",
             "/api/v1/mcp/keys", grant(manage=("nodes",)), PERSONAL),
    ] + [
        read(operation, caller, operation, **arguments)
        for caller in (admin, user)
        for operation, arguments in (
            ("campus.read", {}), ("campus.inbox.list", {}), ("campus.rollouts.list", {}),
            ("nodes.health", {}), ("nodes.assignments", {}), ("nodes.peer-links", {}),
            ("nodes.availability.list", {}), ("scheduler.actions", {}),
            ("chat.status", demo), ("chat.sessions.list", demo),
            ("chat.sessions.read", {**demo, "session_id": "ghost"}),
            ("delegation.tasks.list", {}), ("delegation.tasks.read", {"id": "ghost"}))
    ] + [
        step for caller in (admin, user, reader) for step in (
            change("change a node", caller, "nodes.pool", id=NODE, body={"pool": "test"}),
            change("change the scheduler", caller, "scheduler.tick"),
            change("change the campus", caller, "campus.inbox.answer",
                   body={"items": [{"plane": "demo", "id": "ghost"}], "text": "Yes"}),
            change("chat", caller, "chat.complete", id="demo", body=chat),
            change("delete a session", caller, "chat.sessions.delete", id="demo",
                   session_id="ghost"),
            change("cancel a task", caller, "delegation.tasks.cancel", id="ghost"))
    ] + [
        read("an administrator operation", admin, "delegation.peers.list"),
        read("read the state of a plane", admin, "planes.get", id="demo"),
        change("change a plane", admin, "planes.update", id="demo",
               body={"patch": {"model": {"served_model_name": "renamed"}}}),
        change("permit an office action", admin, "planes.update", id="demo",
               body={"patch": allow}),
        change("permit an office action in a new plane", admin, "planes.create",
               body={"desired_state_v2": {**PLANE, "plane_name": "other",
                                          "office": {**PLANE["office"], **allow["office"]}}}),
        change("replace a plane", admin, "planes.replace", id="demo",
               body={"desired_state_v2": PLANE}),
        change("a field that only the CLI has", admin, "knowledge.apply",
               body={"image": "other:latest"}),
        change("an unknown field", admin, "chat.complete", id="demo",
               body={**chat, "temprature": 1}),
        read("an unknown query field", admin, "nodes.health", query={"nod": NODE}),
        Step("a person permits an office action", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": allow}),
        change("keep the permitted action", admin, "planes.update", id="demo",
               body={"patch": {"model": {"served_model_name": "again"}}}),
        change("remove the permitted action", admin, "planes.update", id="demo",
               body={"patch": {"office": {"policies": None}}}),
        change("make a dangerous tool internal", admin, "planes.update", id="demo",
               body={"patch": {"office": {"tools": {"publish": {"effect": "internal"}}}}}),
        change("add a tool", admin, "planes.update", id="demo",
               body={"patch": {"office": {"tools": {"search": {"effect": "dangerous"}}}}}),
        change("permit more effects to skills of the model", admin, "planes.update", id="demo",
               body={"patch": {"skills": {"programs": {"enabled": True, "model_authoring": {
                   "allowed_effects": ["read", "network"]}}}}}),
        change("permit more effects to a skill", admin, "planes.skills.update", id="demo",
               skill_id="ghost", body={"allowed_effects": ["network"]}),
    ]


def steps():
    result = []
    for path in ("", "/catalog", "/skill.zip", "/keys",
                 "/keys/unknown", "/keys/unknown/impact", "/keys/unknown/audit",
                 "/keys/unknown/rotate", "/keys/unknown/revoke", "/unknown"):
        result += matrix("/api/v1/mcp" + path)
    result += matrix("/mcp")
    for path in ("", "/catalog", "/deliveries", "/test", "/unknown"):
        result += matrix("/api/v1/me/notifications/email" + path)
    result += [
        Step("issue key", "admin", "POST", "/api/v1/mcp/keys", KEY, PERSONAL,
             {"key": "key/id", "secret": "secret"}),
        Step("list keys", "admin", "GET", "/api/v1/mcp/keys"),
        Step("list all keys", "admin", "GET", "/api/v1/mcp/keys?all=1"),
        Step("read key", "admin", "GET", "/api/v1/mcp/keys/{key}"),
        Step("read key of another user", "viewer", "GET", "/api/v1/mcp/keys/{key}"),
        Step("key impact", "admin", "GET", "/api/v1/mcp/keys/{key}/impact"),
        Step("key audit", "admin", "GET", "/api/v1/mcp/keys/{key}/audit"),
        mcp("start a client", ISSUED, "initialize", {"protocolVersion": "2025-11-25"}),
        mcp("list tools", ISSUED, "tools/list"),
        mcp("unknown method", ISSUED, "resources/list"),
        Step("message at the depth limit", ISSUED, "POST", "/mcp", nested(128), LOCAL),
        Step("message above the depth limit", ISSUED, "POST", "/mcp", nested(129), LOCAL),
        mcp("key without an owner", "reader-key", "tools/list"),
        mcp("no key", "", "tools/list"),
        mcp("foreign origin of an MCP client", ISSUED, "tools/list",
            Origin="https://other.test"),
        Step("GET of an MCP client", ISSUED, "GET", "/mcp", None, LOCAL),
        call("discover", ISSUED, "naim_discover"),
        call("describe", ISSUED, "naim_describe", "planes.list"),
        call("read", ISSUED, "naim_read", "planes.list", arguments={}),
        call("read unknown operation", ISSUED, "naim_read", "planes.unknown"),
        call("apply without the scope", ISSUED, "naim_apply", "planes.start",
             arguments={"id": "ghost"}, request_id="1"),
        call("apply a read operation", ISSUED, "naim_apply", "planes.list", request_id="2"),
        call("read a missing object", ISSUED, "naim_read", "planes.get",
             arguments={"id": "ghost"}),
        call("read with wrong arguments", ISSUED, "naim_read", "planes.get",
             arguments={"unknown": 1}),
        call("unknown tool", ISSUED, "naim_unknown"),
        Step("rotate key", "admin", "POST", "/api/v1/mcp/keys/{key}/rotate", {}, PERSONAL),
        Step("revoke key", "admin", "POST", "/api/v1/mcp/keys/{key}/revoke", {}, PERSONAL),
        mcp("revoked key", ISSUED, "tools/list"),
        Step("foreign origin", "admin", "POST", "/api/v1/mcp/keys", KEY,
             {"Origin": "https://other.test"}),
        Step("email foreign origin", "admin", "PUT", "/api/v1/me/notifications/email", {},
             {"Origin": "https://other.test"}),
        Step("email wrong content type", "admin", "PUT", "/api/v1/me/notifications/email",
             "{}", {"Content-Type": "text/plain"}),
    ]
    return result + module_steps()

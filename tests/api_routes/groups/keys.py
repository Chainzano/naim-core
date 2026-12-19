"""MCP transport, access keys and email notifications."""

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
    return result

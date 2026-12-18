"""MCP transport, access keys and email notifications."""

from route_step import Step, matrix

PERSONAL = {"Origin": "http://naim.test"}
KEY = {"name": "assistant", "model": "any", "enabled": True, "revoked": False,
       "expires_at_unix": 0, "gpu_limit_hours": 1, "model_delete": "none",
       "permissions": {"system": {"read": True, "manage": False},
                       "planes": {"read": True, "manage": False}}}

ISSUED = "bearer:{secret}"


def invoke(name, caller, tool, operation=None, **fields):
    body = {"tool": tool, **({"operation": operation} if operation else {}), **fields}
    return Step(name, caller, "POST", "/api/v1/mcp/invoke", body)


def steps():
    result = []
    for path in ("", "/authorize", "/invoke", "/catalog", "/skill.zip", "/keys",
                 "/keys/unknown", "/keys/unknown/impact", "/keys/unknown/audit",
                 "/keys/unknown/rotate", "/keys/unknown/revoke", "/unknown"):
        result += matrix("/api/v1/mcp" + path)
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
        Step("authorize", ISSUED, "POST", "/api/v1/mcp/authorize", {}),
        Step("authorize a key without an owner", "reader-key", "POST",
             "/api/v1/mcp/authorize", {}),
        invoke("discover", ISSUED, "naim_discover"),
        invoke("describe", ISSUED, "naim_describe", "planes.list"),
        invoke("read", ISSUED, "naim_read", "planes.list", arguments={}),
        invoke("read unknown operation", ISSUED, "naim_read", "planes.unknown"),
        invoke("apply without the scope", ISSUED, "naim_apply", "planes.start",
               arguments={"id": "ghost"}, request_id="1"),
        invoke("apply a read operation", ISSUED, "naim_apply", "planes.list"),
        invoke("read a missing object", ISSUED, "naim_read", "planes.get",
               arguments={"id": "ghost"}),
        invoke("read with wrong arguments", ISSUED, "naim_read", "planes.get",
               arguments={"unknown": 1}),
        invoke("unknown tool", ISSUED, "naim_unknown"),
        Step("rotate key", "admin", "POST", "/api/v1/mcp/keys/{key}/rotate", {}, PERSONAL),
        Step("revoke key", "admin", "POST", "/api/v1/mcp/keys/{key}/revoke", {}, PERSONAL),
        Step("authorize a revoked key", ISSUED, "POST", "/api/v1/mcp/authorize", {}),
        Step("foreign origin", "admin", "POST", "/api/v1/mcp/keys", KEY,
             {"Origin": "https://other.test"}),
        Step("email foreign origin", "admin", "PUT", "/api/v1/me/notifications/email", {},
             {"Origin": "https://other.test"}),
        Step("email wrong content type", "admin", "PUT", "/api/v1/me/notifications/email",
             "{}", {"Content-Type": "text/plain"}),
    ]
    return result

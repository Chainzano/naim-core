"""Users, sessions, invites, login links, SSH keys, service accounts,
installation grants and the user storage."""

from route_step import Step, matrix, nested

PUBLIC_KEY = ("ssh-ed25519 "
              "AAAAC3NzaC1lZDI1NTE5AAAAIAABAgMEBQYHCAkKCwwNDg8QERITFBUWFxgZGhscHR4f test")

CONSOLE_CALLERS = ("admin-console", "viewer-console", "writer-key")


def steps():
    result = []
    for path in (
            "state", "me", "service-account/status", "bootstrap/begin", "bootstrap/finish",
            "login/begin", "login/finish", "invite/unknown", "register/begin",
            "register/finish", "invites", "invites/999", "ssh-keys", "ssh-keys/999",
            "ssh/register/begin", "ssh/register/finish",
            "ssh/challenge", "ssh/verify", "cli/challenge", "cli/verify", "service-accounts",
            "service-accounts/unknown",
            "service-accounts/unknown/rotate", "installation-grants",
            "installation-grants/exchange", "installation-grants/audit",
            "installation-grants/unknown", "installation-grants/unknown/ack", "login-links",
            "login-links/999", "login-links/redeem", "users", "users/999", "users/3",
            "users/3/passkeys", "users/3/passkeys/999", "users/3/sessions/unknown",
            "users/3/recovery-invite", "users/3/unknown", "unknown"):
        result += matrix("/api/v1/auth/" + path)
    for path in ("", "/auth-log", "/unknown"):
        result += matrix("/api/v1/user-storage" + path)
    result += [
        Step("body at the depth limit before the sign-in", "", "POST", "/api/v1/auth/login/begin",
             nested(128)),
        Step("body above the depth limit before the sign-in", "", "POST",
             "/api/v1/auth/login/begin", nested(129)),
        Step("create invite", "admin", "POST", "/api/v1/auth/invites", {},
             capture={"invite": "invite/token", "invite_id": "invite/id"}),
        Step("look up invite", "", "GET", "/api/v1/auth/invite/{invite}"),
        Step("begin registration", "", "POST", "/api/v1/auth/register/begin",
             {"invite_token": "{invite}", "username": "new-user"}),
        Step("revoke invite", "admin", "DELETE", "/api/v1/auth/invites/{invite_id}"),
        Step("look up revoked invite", "", "GET", "/api/v1/auth/invite/{invite}"),
        Step("add SSH key", "viewer", "POST", "/api/v1/auth/ssh-keys",
             {"label": "laptop", "public_key": PUBLIC_KEY}),
        Step("list SSH keys", "viewer", "GET", "/api/v1/auth/ssh-keys"),
        Step("SSH challenge without a plane", "", "POST", "/api/v1/auth/ssh/challenge",
             {"username": "viewer", "plane_name": "ghost", "fingerprint": "SHA256:none"}),
        Step("create service account", "admin", "POST", "/api/v1/auth/service-accounts",
             {"name": "ci", "scopes": ["controller:read"], "expires_in_days": 1}),
        Step("list service accounts", "admin", "GET", "/api/v1/auth/service-accounts"),
        Step("service account status", "reader-key", "GET",
             "/api/v1/auth/service-account/status"),
        Step("create login link", "admin", "POST", "/api/v1/auth/login-links",
             {"user_id": 3, "label": "tablet", "expires_in_seconds": 3600, "max_uses": 1}),
        Step("list login links", "admin", "GET", "/api/v1/auth/login-links"),
        Step("list users", "admin", "GET", "/api/v1/auth/users"),
        Step("list sessions", "admin", "GET", "/api/v1/auth/users/3/sessions"),
        Step("change role", "admin", "PATCH", "/api/v1/auth/users/3", {"role": "user"}),
        Step("wrong role name", "admin", "PATCH", "/api/v1/auth/users/3", {"role": "owner"}),
        Step("last administrator", "admin", "PATCH", "/api/v1/auth/users/1", {"role": "user"}),
        Step("add storage user", "admin", "POST", "/api/v1/user-storage",
             {"name": "device", "public_key": PUBLIC_KEY}),
        Step("list storage users", "admin", "GET", "/api/v1/user-storage"),
    ]
    # Check reads and writes with the role of the signed-in user.
    for path in ("users", "users/3", "users/3/passkeys", "invites",
                 "login-links", "service-accounts"):
        result += matrix("/api/v1/auth/" + path, CONSOLE_CALLERS)
    result += matrix("/api/v1/auth/users/3/sessions", CONSOLE_CALLERS, ("GET",))
    result += [
        Step("log out", "viewer-spare", "POST", "/api/v1/auth/logout", {}),
        Step("after log out", "viewer-spare", "GET", "/api/v1/auth/me"),
        Step("log out wrong method", "viewer", "GET", "/api/v1/auth/logout"),
        Step("log out anonymous", "", "POST", "/api/v1/auth/logout", {}),
        Step("revoke sessions", "admin", "DELETE", "/api/v1/auth/users/3/sessions"),
        Step("after revoked sessions", "viewer", "GET", "/api/v1/auth/me"),
    ]
    return result

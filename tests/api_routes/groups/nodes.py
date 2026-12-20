"""Node routes of the operators and of the node agents."""

from controller_fixture import NODE, NODE_PUBLIC_KEY
from groups.planes import create_plane
from route_step import Step, matrix

OPERATOR_CALLERS = ("", "viewer", "reader-key", "writer-key", "admin")
AGENT_CALLERS = ("", "admin", "node")


def steps():
    result = []
    for path in ("hosts", "peer-links", "release-rollouts", "hosts/ghost/revoke",
                 "hosts/ghost/rotate-key", "hosts/ghost/reset-onboarding",
                 "hosts/ghost/storage-role", "hosts/ghost/pool", "hosts/ghost",
                 "hosts/ghost/unknown"):
        result += matrix("/api/v1/hostd/" + path, OPERATOR_CALLERS)
    for path in (
            "register", "session/open", "session/heartbeat", "assignments/next",
            "assignments/999/progress", "assignments/999/applied", "assignments/999/failed",
            "assignments/999", "observations", "telemetry", "events", "disk-runtime-state",
            "disk-runtime-state/load", "file-transfer-tickets",
            "file-transfer-tickets/validate", "image-transfer-tickets",
            "file-upload-tickets", "file-upload-tickets/validate",
            "model-artifacts/chunks/request", "model-artifacts/chunks/poll",
            "model-artifacts/manifest/request", "model-artifacts/manifest/poll",
            "controller-checks/exchange", "training-budget/exchange",
            "training-uploads/exchange", "unknown"):
        result += matrix("/api/v1/hostd/" + path, AGENT_CALLERS)
    hosts = "/api/v1/hostd/hosts/" + NODE
    result += [
        Step("list nodes", "viewer", "GET", "/api/v1/hostd/hosts"),
        Step("provision", "admin", "POST", "/api/v1/hostd/hosts", {"node_name": "node-new"},
             capture={"onboarding": "onboarding_key"}),
        Step("register wrong key", "", "POST", "/api/v1/hostd/register",
             {"node_name": "node-new", "onboarding_key": "wrong"}),
        Step("register", "", "POST", "/api/v1/hostd/register",
             {"node_name": "node-new", "onboarding_key": "{onboarding}",
              "public_key_base64": NODE_PUBLIC_KEY}),
        Step("register again", "", "POST", "/api/v1/hostd/register",
             {"node_name": "node-new", "onboarding_key": "{onboarding}"}),
        Step("heartbeat of another node", "node", "POST", "/api/v1/hostd/session/heartbeat",
             {"node_name": "node-new"}),
        Step("session without a signature", "", "POST", "/api/v1/hostd/session/open",
             {"node_name": NODE}),
        *create_plane(),
        Step("start plane", "admin", "POST", "/api/v1/planes/demo/start", {}),
        Step("next assignment", "node", "POST", "/api/v1/hostd/assignments/next",
             {"node_name": NODE, "wait_ms": 1000}),
        Step("assignment progress", "node", "POST", "/api/v1/hostd/assignments/1/progress",
             {"phase": "running", "percent": 10}),
        Step("assignment failed", "node", "POST", "/api/v1/hostd/assignments/1/failed",
             {"status_message": "no image"}),
        Step("retry assignment", "admin", "POST", "/api/v1/retry-host-assignment?id=1"),
        Step("assignment applied", "node", "POST", "/api/v1/hostd/assignments/1/applied", {}),
        Step("node event", "node", "POST", "/api/v1/hostd/events",
             {"category": "node", "event_type": "started", "message": "started"}),
        Step("release without a manifest", "admin", "POST", "/api/v1/hostd/release-rollouts", {}),
        Step("release without the node image", "admin", "POST",
             "/api/v1/hostd/release-rollouts", {"manifest": {"tag": "r1", "images": {}}}),
        Step("pool", "admin", "POST", hosts + "/pool", {"pool": "blue"}),
        Step("storage role", "admin", "POST", hosts + "/storage-role", {"enabled": True}),
        Step("rotate key", "admin", "POST", hosts + "/rotate-key",
             {"public_key_base64": NODE_PUBLIC_KEY}),
        Step("reset onboarding", "admin", "POST", hosts + "/reset-onboarding", {}),
        Step("revoke", "admin", "POST", hosts + "/revoke", {}),
        Step("revoked agent", "node", "POST", "/api/v1/hostd/session/heartbeat", {}),
        Step("release without a connected node", "admin", "POST",
             "/api/v1/hostd/release-rollouts",
             {"manifest": {"tag": "r1", "images": {"naim-cli": "registry.example/naim-cli:r1"}}}),
    ]
    return result

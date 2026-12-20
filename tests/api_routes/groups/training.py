"""Training routes through the router. The golden file of the training service
covers their content."""

from controller_fixture import NODE
from route_step import Step, matrix

CALLERS = ("", "viewer", "operator", "writer-key", "admin")
DIGEST = "a" * 64


def steps():
    result = []
    for path in (
            "presets", "preflight", "datasets/inspect", "datasets/prepare", "artifacts",
            "blocks", "resources", "executors", "executors/ghost", "runtime", "plans",
            "plans/ghost", "drafts", "drafts/ghost", "drafts/ghost/estimate",
            "drafts/ghost/validate", "drafts/ghost/start", "jobs", "jobs/ghost",
            "jobs/ghost/stop", "jobs/ghost/resume", "jobs/ghost/hide", "jobs/ghost/metrics",
            "jobs/ghost/logs", "jobs/ghost/events", "jobs/ghost/unknown",
            "inspections/ghost", "runs", "runs/compare", "runs/ghost", "runs/ghost/stop",
            "runs/ghost/resume", "runs/ghost/hide", "runs/ghost/fail", "runs/ghost/stages/one",
            "runs/ghost/snapshot", "runs/ghost/results", "runs/ghost/notifications",
            "runs/ghost/blocks/one/recover", "runs/ghost/cleanup/plan",
            "runs/ghost/cleanup/execute", "runs/ghost/cleanup/status",
            "runs/ghost/storage/plan", "runs/ghost/storage/execute",
            "runs/ghost/storage/cancel", "runs/ghost/storage/status",
            "runs/ghost/storage/retention", "runs/ghost/storage/inspect",
            "runs/ghost/storage/release", "storage/browse", "storage/browse/ghost",
            "storage/policy/" + NODE, "credentials", "credentials/huggingface", "operators/999",
            "uploads", "uploads/ghost", "budgets", "budgets/ghost", "budgets/ghost/history",
            "budgets/ghost/leases", "controller-links", "controller-links/identity",
            "controller-links/exchange", "controller-links/" + DIGEST,
            "controller-links/" + DIGEST + "/check", "peers", "unknown", "nested/jobs"):
        result += matrix("/api/v1/training/" + path, CALLERS)
    # An action of an upload has only POST.
    result += matrix("/api/v1/training/uploads/ghost/complete", CALLERS, methods=("POST",))
    return result + [
        Step("grant an operator", "admin", "PUT", "/api/v1/training/operators/3", {}),
        Step("revoke an operator", "admin", "DELETE", "/api/v1/training/operators/3"),
        Step("grant an operator with naim-cli", "admin-console", "PUT",
             "/api/v1/training/operators/3", {}),
        Step("revoke an operator with naim-cli", "admin-console", "DELETE",
             "/api/v1/training/operators/3"),
        Step("grant an administrator", "admin", "PUT", "/api/v1/training/operators/1", {}),
        Step("query", "admin", "GET", "/api/v1/training/runs?limit=1"),
        Step("compare", "admin", "GET", "/api/v1/training/runs/compare?ids=one,two"),
    ]

"""Health, read model, events, telemetry, scheduler, bundles, campus and the
paths that no handler knows."""

from groups.planes import create_plane
from route_step import Step, matrix

READ_MODEL = ("state", "dashboard", "host-assignments", "host-observations", "host-health",
              "disk-state", "rollout-actions", "rebalance-plan", "events", "campus",
              "campus/inbox", "campus/rollouts")


def steps():
    result = matrix("/health") + matrix("/api/v1/health")
    for path in ("state", "dashboard", "host-assignments", "host-observations",
                 "host-health", "disk-state", "rollout-actions", "rebalance-plan", "events",
                 "telemetry/health", "telemetry/metrics", "telemetry/snapshot",
                 "node-availability", "scheduler-tick", "reconcile-rebalance-proposals",
                 "reconcile-rollout-actions", "apply-rebalance-proposal",
                 "set-rollout-action-status", "enqueue-rollout-eviction",
                 "apply-ready-rollout-action", "retry-host-assignment", "bundles/validate",
                 "bundles/preview", "bundles/plan", "bundles/host-plan",
                 "bundles/import", "bundles/apply", "campus",
                 "campus/inbox", "campus/inbox/approvals", "campus/inbox/answers",
                 "campus/inbox/unknown", "campus/rollouts", "campus/rollouts/ghost",
                 "campus/rollouts/ghost/pause", "campus/rollouts/ghost/resume",
                 "campus/rollouts/ghost/stop", "campus/rollouts/ghost/unknown", "unknown"):
        result += matrix("/api/v1/" + path)
    for path in ("events/stream", "live/stream", "telemetry/stream"):
        result += matrix("/api/v1/" + path, stream=True)
    result += matrix("/") + matrix("/unknown") + matrix("/api/v2/planes")
    bundle = "bundle=/missing/bundle"
    result += [
        Step("availability", "admin", "POST",
             "/api/v1/node-availability?node=node-a&availability=draining"),
        Step("wrong availability", "admin", "POST",
             "/api/v1/node-availability?node=node-a&availability=gone"),
        Step("read availability", "viewer", "GET", "/api/v1/node-availability?node=node-a"),
        Step("assignments of a node", "viewer", "GET",
             "/api/v1/host-assignments?node=node-a"),
        Step("events with a limit", "viewer", "GET", "/api/v1/events?limit=1"),
        Step("events with a wrong limit", "viewer", "GET", "/api/v1/events?limit=x"),
        Step("retry unknown", "admin", "POST", "/api/v1/retry-host-assignment?id=999"),
        Step("rollout status", "admin", "POST",
             "/api/v1/set-rollout-action-status?id=999&status=acknowledged"),
        Step("eviction unknown", "admin", "POST", "/api/v1/enqueue-rollout-eviction?id=999"),
        Step("ready action unknown", "admin", "POST",
             "/api/v1/apply-ready-rollout-action?id=999"),
        Step("proposal unknown", "admin", "POST",
             "/api/v1/apply-rebalance-proposal?worker=ghost"),
        Step("id is not a number", "admin", "POST",
             "/api/v1/set-rollout-action-status?id=abc&status=acknowledged"),
        Step("id is not a number", "admin", "POST", "/api/v1/enqueue-rollout-eviction?id=abc"),
        Step("id is not a number", "admin", "POST", "/api/v1/apply-ready-rollout-action?id=abc"),
        Step("missing bundle", "admin", "POST", "/api/v1/bundles/validate?" + bundle),
        Step("missing bundle", "admin", "POST", "/api/v1/bundles/preview?" + bundle),
        Step("missing bundle", "admin", "POST", "/api/v1/bundles/plan?" + bundle),
        Step("missing bundle", "admin", "POST", "/api/v1/bundles/host-plan?" + bundle),
        Step("missing bundle", "admin", "POST", "/api/v1/bundles/import?" + bundle),
        Step("missing bundle", "admin", "POST", "/api/v1/bundles/apply?" + bundle),
        Step("rollout to an unknown plane", "admin", "POST", "/api/v1/campus/rollouts",
             {"planes": ["ghost"], "text": "Do it"}),
    ]
    result.append(Step("availability", "admin", "POST",
                       "/api/v1/node-availability?node=node-a&availability=active"))
    result += create_plane()
    result += [Step("with a plane", "viewer", "GET", "/api/v1/" + path) for path in READ_MODEL]
    result += [Step("with a plane", "admin", "POST", "/api/v1/" + path, {})
               for path in ("scheduler-tick", "reconcile-rebalance-proposals",
                            "reconcile-rollout-actions")]
    result += [Step("bundle without GPU placement", "admin", "POST", "/api/v1/bundles/" + action +
                    "?bundle={repo}/config/v2-llm-backend-only")
               for action in ("validate", "preview", "plan", "host-plan", "import", "apply")]
    return result

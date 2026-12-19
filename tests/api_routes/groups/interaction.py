"""Chat, sessions, subjects, memory, skill authoring and skill calls."""

from groups.planes import PLANE_CALLERS, create_plane
from route_step import Step, matrix

CHAT = {"model": "demo-model", "messages": [{"role": "user", "content": "Hello"}]}


def plane_steps(plane):
    root = "/api/v1/planes/" + plane
    result = []
    for path in ("/interaction/status", "/interaction/models", "/interaction/sessions",
                 "/interaction/sessions/search", "/interaction/sessions/ghost",
                 "/interaction/chat/completions", "/interaction/chat/completions/prepare",
                 "/interaction/chat/completions/stream", "/interaction/skill-runs",
                 "/interaction/skill-calls/1/ctx",
                 "/interaction/skill-calls/1/packages/" + "a" * 64, "/interaction/unknown",
                 "/subjects/resolve", "/subjects/memory", "/subjects/memory/search",
                 "/skill-authoring/jobs", "/skill-authoring/jobs/ghost",
                 "/skill-authoring/jobs/ghost/cancel"):
        result += matrix(root + path, PLANE_CALLERS)
    result += [
        Step("chat", "admin", "POST", root + "/interaction/chat/completions", CHAT),
        Step("prepare", "admin", "POST", root + "/interaction/chat/completions/prepare", CHAT),
        Step("stream", "admin", "POST", root + "/interaction/chat/completions/stream", CHAT,
             stream=True),
        Step("search sessions", "admin", "GET", root + "/interaction/sessions/search?q=hello"),
        Step("resolve subject", "plane-key", "POST", root + "/subjects/resolve",
             {"subject_id": "user-1"}),
        Step("resolve subject", "subject-key", "POST", root + "/subjects/resolve",
             {"subject_id": "user-1"}),
    ]
    return result


def steps():
    # The end of a forwarded path does not select the chat stream.
    forwarded = [
        Step("forwarded path with the text of a stream", caller, "POST",
             "/api/v1/planes/demo/" + prefix + "/interaction/chat/completions/stream", CHAT)
        for prefix in ("apps/a", "office", "webgateway", "knowledge-vault")
        for caller in ("", "admin")]
    return plane_steps("ghost") + create_plane() + plane_steps("demo") + forwarded

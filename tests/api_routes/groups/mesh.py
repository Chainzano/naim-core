"""Task delegation."""

from route_step import Step, matrix


def steps():
    result = []
    for path in ("", "/exchange", "/tasks", "/tasks/ghost", "/interrupted",
                 "/confirm-stopped", "/identity", "/peers", "/peers/ghost", "/executors",
                 "/unknown"):
        result += matrix("/api/v1/delegation" + path)
    result += [
        Step("unknown peer", "admin", "POST", "/api/v1/delegation/peers",
             {"identity": {}, "endpoint": "http://127.0.0.1:1", "policy": {}}),
    ]
    return result

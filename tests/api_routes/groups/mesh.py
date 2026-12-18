"""Task delegation and the Maglev device routes."""

from route_step import Step, matrix


def steps():
    result = []
    for path in ("", "/exchange", "/tasks", "/tasks/ghost", "/interrupted",
                 "/confirm-stopped", "/identity", "/peers", "/peers/ghost", "/executors",
                 "/unknown"):
        result += matrix("/api/v1/delegation" + path)
    for path in ("/devices", "/devices/register", "/devices/presence", "/devices/active",
                 "/devices/revoke", "/relay/send", "/relay/poll", "/relay/ack", "/unknown"):
        result += matrix("/api/v1/maglev" + path, ("", "viewer", "plane-key", "admin"))
    result += [
        Step("register device", "viewer", "POST", "/api/v1/maglev/devices/register",
             {"deviceId": "laptop", "deviceName": "Laptop"}),
        Step("list devices", "viewer", "GET", "/api/v1/maglev/devices"),
        Step("device presence", "viewer", "POST", "/api/v1/maglev/devices/presence",
             {"deviceId": "laptop"}),
        Step("active device", "viewer", "POST", "/api/v1/maglev/devices/active",
             {"deviceId": "laptop"}),
        Step("send to a device", "viewer", "POST", "/api/v1/maglev/relay/send",
             {"messageId": "message-1", "sourceDeviceId": "laptop",
              "targetDeviceId": "laptop", "payloadCiphertext": "AAAA"}),
        Step("poll messages", "viewer", "POST", "/api/v1/maglev/relay/poll",
             {"deviceId": "laptop"}),
        Step("confirm messages", "viewer", "POST", "/api/v1/maglev/relay/ack",
             {"deviceId": "laptop", "messageIds": ["message-1"]}),
        Step("device of another user", "admin", "POST", "/api/v1/maglev/devices/presence",
             {"deviceId": "laptop"}),
        Step("revoke device", "viewer", "POST", "/api/v1/maglev/devices/revoke",
             {"deviceId": "laptop"}),
        Step("unknown peer", "admin", "POST", "/api/v1/delegation/peers",
             {"identity": {}, "endpoint": "http://127.0.0.1:1", "policy": {}}),
    ]
    return result

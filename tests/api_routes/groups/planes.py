"""Planes: the registry, lifecycle and the feature routes of one plane."""

import json

from controller_fixture import NODE
from route_step import Step, matrix

VALIDATION = "/api/v1/plane-editor/validation"
SCHEMA = "/api/v1/plane-editor/schema"
TEMPLATES = "/api/v1/plane-editor/templates/"
TOKEN = "/api/v1/planes/{}/service-tokens/sampleapp"
CONVERSATIONS = "/api/v1/planes/{}/service-conversations/id-plane-key"
RENDERING = "/api/v1/planes/{}/rendering/{}"
SKILLS = "/api/v1/skills-factory"
ADMIN_CALLERS = ("", "viewer", "writer-key", "admin")
PLANE_CALLERS = ("", "viewer", "plane-key", "admin")
PLANE = {
    "version": 2, "plane_name": "demo", "plane_mode": "llm",
    "placement": {"execution_node": NODE},
    "model": {"source": {"type": "local", "path": "/models/demo"},
              "materialization": {"mode": "reference", "local_path": "/models/demo"},
              "served_model_name": "demo-model"},
    "runtime": {"engine": "llama.cpp", "workers": 1},
    "infer": {"replicas": 1},
    "skills": {"enabled": True},
    "office": {"enabled": True},
    "app": {"enabled": False},
}

# A worker node needs a GPU, 32 GB of RAM and a storage disk of 100 GB.
OBSERVATION = {
    "node_name": NODE, "status": "idle", "heartbeat_at": "{now}",
    "gpu_telemetry_json": json.dumps({
        "contract_version": 2, "source": "test", "backend": "cuda", "collected_at": "{now}",
        "devices": [{
            "gpu_device": "0", "total_vram_mb": 24000, "used_vram_mb": 0, "free_vram_mb": 24000,
            "total_vram_available": True, "used_vram_available": True, "free_vram_available": True,
        }]}),
    "cpu_telemetry_json": json.dumps({"source": "test", "total_memory_bytes": 64 << 30}),
    "disk_telemetry_json": json.dumps({
        "source": "test",
        "items": [{"disk_name": "storage-root", "mount_point": "/storage",
                   "total_bytes": 500 << 30, "free_bytes": 400 << 30}]}),
}

NO_MODE = {"version": 2, "plane_name": "demo", "plane_mode": "",
           "placement": PLANE["placement"], "runtime": {"engine": "custom", "workers": 1}}
SHARED_GPU = {"worker": {"share_mode": "shared", "gpu_fraction": 0.45, "memory_cap_mb": 10000}}
# The node has one GPU.
NO_PLACE = {"runtime": {"engine": "llama.cpp", "workers": 2}, "infer": {"replicas": 2}}


def with_second_model(name, settings):
    return {**PLANE, "plane_name": name, "resources": SHARED_GPU,
            "models": [{"name": "second", "model": PLANE["model"], **settings}]}


def create_plane():
    """The node connects and reports a free GPU, so that the plane gets a place."""
    return [
        Step("heartbeat", "node", "POST", "/api/v1/hostd/session/heartbeat", {}),
        Step("report a GPU", "node", "POST", "/api/v1/hostd/observations", OBSERVATION),
        Step("create plane", "admin", "POST", "/api/v1/planes", {"desired_state_v2": PLANE}),
    ]


def feature_steps(plane):
    root = "/api/v1/planes/" + plane
    result = []
    for path in ("/skills", "/skills/ghost", "/skills/ghost/attach",
                 "/skills/packages/" + "a" * 64, "/skills/ghost/egress-grants",
                 "/skills/ghost/egress-grants/999", "/webgateway", "/webgateway/status",
                 "/webgateway/resolve", "/webgateway/sessions", "/webgateway/review-response",
                 "/voice-listener", "/voice-listener/status", "/voice-listener/transcribe",
                 "/voice-maker", "/voice-maker/status", "/voice-maker/v1/audio/speech",
                 "/apps", "/apps/app/status", "/reflection"):
        result += matrix(root + path, PLANE_CALLERS)
    for caller in ("reader-key", "writer-key"):
        for method, suffix in (("PATCH", ""), ("DELETE", ""), ("POST", "/attach")):
            result.append(Step("skill permissions", caller, method,
                               root + "/skills/ghost" + suffix, "{}"))
    result += matrix(root + "/agents", ("", "admin", "agents-key"))
    for path in ("/agents/ghost", "/agents/ghost/invoke", "/agents/ghost/status",
                 "/agents/ghost/context", "/agents/ghost/policies",
                 "/agents/ghost/policies/draft", "/agents/ghost/policies/publish",
                 "/agents/ghost/policies/evaluate", "/agents/ghost/storage"):
        result += matrix(root + path, ("", "agents-key"))
    return result


def steps():
    result = matrix("/api/v1/planes")
    result += matrix(VALIDATION, ("", "viewer", "reader-key", "writer-key", "admin"))
    for path in (SCHEMA, TEMPLATES + "llm"):
        result += matrix(path, ("", "plane-key", "viewer", "reader-key"))
    result += [Step("compute template", "viewer", "GET", TEMPLATES + "compute"),
               Step("unknown template", "viewer", "GET", TEMPLATES + "other"),
               Step("template with names", "viewer", "GET",
                    TEMPLATES + "llm?plane_name=demo&node=" + NODE),
               Step("template with a wrong name", "viewer", "GET",
                    TEMPLATES + "llm?plane_name=Demo"),
               Step("template with an unknown model", "viewer", "GET",
                    TEMPLATES + "llm?model=model-ghost")]
    for path in ("", "/start", "/stop", "/restart", "/dashboard", "/unknown", "/nested/start"):
        result += matrix("/api/v1/planes/ghost" + path)
    for path in (TOKEN.format("ghost"), CONVERSATIONS.format("ghost"),
                 RENDERING.format("ghost", "compose"), RENDERING.format("ghost", "inference")):
        result += matrix(path, ADMIN_CALLERS)
    result += feature_steps("ghost")
    result += create_plane()
    result += [
        Step("create invalid", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": {**PLANE, "plane_mode": "wrong"}}),
        Step("create without a model reference", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": {**PLANE, "model": {"source": {"type": "library"}}}}),
        Step("create without plane_mode", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": NO_MODE}),
        Step("create with a wrong type of version", "admin", "POST", "/api/v1/planes",
             {**PLANE, "version": "2"}),
        Step("create on an unknown node", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": {**PLANE, "placement": {"execution_node": "ghost"}}}),
        Step("create with too many workers", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": {**PLANE, "plane_name": "large",
                                   "runtime": {"engine": "llama.cpp", "workers": 2},
                                   "infer": {"replicas": 2}}}),
        Step("replace with another name", "admin", "PUT", "/api/v1/planes/demo",
             {"desired_state_v2": {**PLANE, "plane_name": "other"}}),
        Step("replace without plane_mode", "admin", "PUT", "/api/v1/planes/demo",
             {"desired_state_v2": NO_MODE}),
        Step("replace on an unknown node", "admin", "PUT", "/api/v1/planes/demo",
             {"desired_state_v2": {**PLANE, "placement": {"execution_node": "ghost"}}}),
        Step("patch to an unknown node", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": {"placement": {"execution_node": "ghost"}}}),
        Step("list", "viewer", "GET", "/api/v1/planes"),
        Step("read", "viewer", "GET", "/api/v1/planes/demo"),
        Step("dashboard", "viewer", "GET", "/api/v1/planes/demo/dashboard"),
        Step("state", "viewer", "GET", "/api/v1/state?plane=demo"),
        Step("patch", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": {"model": {"served_model_name": "renamed"}}}),
        Step("patch invalid", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": {"plane_mode": "wrong"}}),
        Step("replace", "admin", "PUT", "/api/v1/planes/demo", {"desired_state_v2": PLANE}),
        Step("patch the current generation", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": {}, "expected_generation": 3}),
        Step("patch an old generation", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": {}, "expected_generation": 3}),
        Step("replace an old generation", "admin", "PUT", "/api/v1/planes/demo",
             {"desired_state_v2": PLANE, "expected_generation": 3}),
        Step("patch a wrong generation", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": {}, "expected_generation": "3"}),
        Step("check the loss of data", "admin", "POST", VALIDATION,
             {"plane_name": "demo", "patch": {"skills": {"enabled": False}}}),
        Step("check a change", "writer-key", "POST", VALIDATION,
             {"plane_name": "demo", "patch": {"model": {"served_model_name": "checked"}}}),
        Step("check a new plane", "admin", "POST", VALIDATION,
             {"desired_state_v2": {**PLANE, "plane_name": "other"}}),
        Step("check an invalid change", "admin", "POST", VALIDATION,
             {"plane_name": "demo", "patch": {"plane_mode": "wrong"}}),
        Step("check another name", "admin", "POST", VALIDATION,
             {"plane_name": "demo", "patch": {"plane_name": "other"}}),
        Step("check a patch without a plane", "admin", "POST", VALIDATION, {"patch": {}}),
        Step("check two states", "admin", "POST", VALIDATION,
             {"desired_state": {}, "desired_state_v2": PLANE}),
        Step("check an unknown plane", "admin", "POST", VALIDATION,
             {"plane_name": "ghost", "patch": {}}),
        Step("start by viewer", "viewer", "POST", "/api/v1/planes/demo/start", {}),
        Step("start", "admin", "POST", "/api/v1/planes/demo/start", {}),
        Step("patch a running plane", "admin", "PATCH", "/api/v1/planes/demo",
             {"patch": {"model": {"served_model_name": "renamed"}}}),
        Step("restart by viewer", "viewer", "POST", "/api/v1/planes/demo/restart", {}),
        Step("restart", "writer-key", "POST", "/api/v1/planes/demo/restart", {}),
        Step("stop", "admin", "POST", "/api/v1/planes/demo/stop", {}),
    ]
    result += feature_steps("demo")
    result += [
        Step("render Compose", "admin", "GET", RENDERING.format("demo", "compose")),
        Step("render Compose of a node", "admin", "GET",
             RENDERING.format("demo", "compose?node=" + NODE)),
        Step("render Compose of an unknown node", "admin", "GET",
             RENDERING.format("demo", "compose?node=ghost")),
        Step("render the inference configuration", "admin", "GET",
             RENDERING.format("demo", "inference")),
        Step("issue a service token", "admin", "POST", TOKEN.format("demo"), {}),
        Step("revoke a service token", "admin", "DELETE", TOKEN.format("demo")),
        Step("revoke it again", "admin", "DELETE", TOKEN.format("demo")),
        Step("issue a service token with naim-cli", "admin-console", "POST",
             TOKEN.format("demo"), {}),
        Step("revoke a service token with naim-cli", "admin-console", "DELETE",
             TOKEN.format("demo")),
        Step("issue a service token as a user of naim-cli", "viewer-console", "POST",
             TOKEN.format("demo"), {}),
        Step("count conversations", "admin", "GET", CONVERSATIONS.format("demo")),
        Step("count conversations with naim-cli", "admin-console", "GET",
             CONVERSATIONS.format("demo")),
        Step("delete no conversations", "admin", "DELETE", CONVERSATIONS.format("demo"),
             {"expected_sessions": 1}),
        Step("delete no conversations with naim-cli", "admin-console", "DELETE",
             CONVERSATIONS.format("demo"), {"expected_sessions": 1}),
        Step("create a plane with two models", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": with_second_model("pair", {"resources": SHARED_GPU})}),
        Step("replace with a model that has no place", "admin", "PUT", "/api/v1/planes/pair",
             {"desired_state_v2": with_second_model("pair", NO_PLACE)}),
        Step("the refused model left the generation", "admin", "PATCH", "/api/v1/planes/pair",
             {"patch": {}, "expected_generation": 1}),
        Step("create with a model that has no place", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": with_second_model("trio", NO_PLACE)}),
        Step("the refused model left no plane", "admin", "GET", "/api/v1/planes/trio"),
        Step("create with a model in a system folder", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": {**PLANE, "plane_name": "system", "model": {
                 **PLANE["model"],
                 "materialization": {"mode": "reference", "local_path": "/run/demo"}}}}),
        Step("create a plane without skills", "admin", "POST", "/api/v1/planes",
             {"desired_state_v2": {**PLANE, "plane_name": "plain", "resources": SHARED_GPU,
                                   "skills": {"enabled": False}}}),
        Step("create a skill", "admin", "POST", SKILLS, {"id": "note", "name": "Note"}),
        Step("attach the skill", "admin", "POST", "/api/v1/planes/pair/skills/note/attach", {}),
        Step("delete one model of a plane", "admin", "DELETE", "/api/v1/planes/pair--second"),
        # Without its node, the plane stops but it cannot start.
        Step("start again", "admin", "POST", "/api/v1/planes/demo/start", {}),
        Step("revoke the node", "admin", "POST", "/api/v1/hostd/hosts/" + NODE + "/revoke", {}),
        Step("restart without a node", "admin", "POST", "/api/v1/planes/demo/restart", {}),
        # These requests are good, but the plane has no place now.
        Step("attach the skill without a node", "admin", "POST",
             "/api/v1/planes/plain/skills/note/attach", {}),
        Step("delete the skill without a node", "admin", "DELETE", SKILLS + "/note"),
        Step("read the stopped plane", "admin", "GET", "/api/v1/planes/demo"),
        Step("delete", "writer-key", "DELETE", "/api/v1/planes/demo"),
        Step("read deleted", "admin", "GET", "/api/v1/planes/demo"),
    ]
    return result

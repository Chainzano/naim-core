"""Model library and Skills Factory."""

from route_step import Step, matrix

CALLERS = ("", "viewer", "reader-key", "writer-key", "admin")


def steps():
    result = []
    for path in ("", "/huggingface-auth", "/inspection", "/download", "/quantize", "/jobs", "/jobs/stop",
                 "/jobs/resume", "/jobs/hide", "/deletion-status", "/unknown"):
        result += matrix("/api/v1/model-library" + path, CALLERS)
    factory = "/api/v1/skills-factory"
    for path in ("", "/ghost", "/ghost/versions", "/ghost/versions/1",
                 "/ghost/versions/1/package", "/ghost/versions/1/approve",
                 "/ghost/versions/1/revoke", "/groups", "/groups/rename", "/groups/delete",
                 "/ghost/unknown"):
        result += matrix(factory + path, CALLERS)
    result += [
        # A name that the controller refuses: no request leaves the test.
        Step("inspect a wrong name", "admin", "POST", "/api/v1/model-library/inspection",
             {"source_repo": "https://example.org/a/b"}),
        Step("stop unknown job", "admin", "POST", "/api/v1/model-library/jobs/stop",
             {"job_id": "ghost"}),
        Step("delete unknown model", "admin", "DELETE", "/api/v1/model-library",
             {"path": "/models/ghost"}),
        Step("delete unknown model by id", "admin", "DELETE", "/api/v1/model-library",
             {"model_id": "model-ghost"}),
        Step("delete unknown model by id", "writer-key", "DELETE", "/api/v1/model-library",
             {"model_id": "model-ghost"}),
        Step("delete a model with a wrong id", "admin", "DELETE", "/api/v1/model-library",
             {"model_id": 5}),
        Step("status of an unknown deletion", "admin", "POST",
             "/api/v1/model-library/deletion-status", {"plan_id": "ghost", "run_id": "ghost"}),
        Step("status of an unknown deletion", "writer-key", "POST",
             "/api/v1/model-library/deletion-status", {"plan_id": "ghost", "run_id": "ghost"}),
        Step("create group", "admin", "POST", factory + "/groups", {"path": "reports"}),
        Step("create skill", "admin", "POST", factory,
             {"id": "weekly", "name": "Weekly", "group_path": "reports"}),
        Step("create skill again", "admin", "POST", factory, {"id": "weekly", "name": "Weekly"}),
        Step("list skills", "viewer", "GET", factory),
        Step("read skill", "viewer", "GET", factory + "/weekly"),
        Step("create version", "admin", "POST", factory + "/weekly/versions",
             {"kind": "instructions", "usage": "Write the report."}),
        Step("read version", "viewer", "GET", factory + "/weekly/versions/1"),
        # The controller refuses it before the approval, so the draft stays.
        Step("approve version without a plane name", "admin", "POST",
             factory + "/weekly/versions/1/approve", {"plane": ""}),
        Step("approve version", "admin", "POST", factory + "/weekly/versions/1/approve"),
        Step("revoke version", "admin", "POST", factory + "/weekly/versions/1/revoke",
             {"reason": "old"}),
        Step("rename skill", "admin", "PATCH", factory + "/weekly", {"name": "Monthly"}),
        Step("delete skill", "admin", "DELETE", factory + "/weekly"),
    ]
    return result

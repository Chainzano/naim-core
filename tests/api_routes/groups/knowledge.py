"""Knowledge Vault routes of the controller and of one plane, without a running
vault. The golden file of the runtime proxy covers the forwarded requests."""

from groups.planes import PLANE_CALLERS, create_plane
from route_step import matrix

FORWARDED = (
    "/blocks", "/blocks/ghost", "/blocks/purge-batch", "/blocks/purge-prefix", "/heads",
    "/heads/ghost", "/relations", "/relations/ghost", "/search", "/context", "/query-route",
    "/source-ingest", "/log-segments", "/capsules", "/capsules/ghost", "/overlays",
    "/replica-merges", "/reviews", "/repair", "/cleanup", "/sources", "/jobs", "/jobs/ghost",
    "/jobs/ghost/events", "/markdown-export", "/markdown-import", "/client-sync",
    "/graph-activity", "/graph-overview", "/graph-neighborhood", "/catalog")


def steps():
    result = []
    for path in ("", "/status", "/candidates", "/elect", "/apply", "/attach", "/stop",
                 "/unregister", "/unknown", "/searching") + FORWARDED:
        result += matrix("/api/v1/knowledge-vault" + path,
                         ("", "viewer", "reader-key", "writer-key", "admin"))
    result += create_plane()
    for plane in ("ghost", "demo"):
        for path in ("/status", "/candidates", "/elect", "/apply", "/attach", "/stop",
                     "/unknown") + FORWARDED:
            result += matrix("/api/v1/planes/" + plane + "/knowledge-vault" + path,
                             PLANE_CALLERS)
    return result

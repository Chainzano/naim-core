import { planeEditorPayload } from "./planeEditorRoutes.js";

// Default controller API answers for operator UI tests. A test can add routes
// after this one; Playwright uses the last matching route first.
export async function installApiFixtures(page) {
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) =>
      route.fulfill({
        status: 200,
        contentType: "application/json",
        body: JSON.stringify(payload),
      });

    const planeEditor = planeEditorPayload(path);
    if (planeEditor) return json(planeEditor);
    if (path.endsWith("/events/stream") || path.endsWith("/live/stream")) {
      return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    }
    if (path.endsWith("/me/notifications/email")) return json({ email: "", configured: false, enabled: false, transport_ready: true, event_types: ["*"], severities: ["error", "critical"], recoveries: true });
    if (path.endsWith("/me/notifications/email/catalog")) return json({ items: [{ id: "host-assignment.failed", category: "host-assignment", type: "failed" }] });
    if (path.endsWith("/me/notifications/email/deliveries")) return json({ items: [] });
    if (path.endsWith("/mcp/catalog")) return json({ modules: { system: "System and nodes", planes: "Planes" }, owner_user_id: 1, owner_role: "admin" });
    if (path.endsWith("/mcp/keys")) return json({ keys: [] });
    if (path.endsWith("/auth/state")) {
      return json({
        authenticated: true,
        setup_required: false,
        user: { username: "ui-audit", role: "admin" },
      });
    }
    if (path.endsWith("/dashboard")) {
      return json({
        alarm_levels: { temperature_c: 85, memory_fraction: 0.9 },
        plane: { total: 0 },
        runtime: { ready_nodes: 0 },
        rollout: { total_actions: 0 },
        alerts: { total: 0 },
        peer_links: { items: [], summary: { total: 0, direct: 0, partial: 0, stale: 0 } },
      });
    }
    if (path.endsWith("/knowledge-vault/graph-overview")) {
      return json({ nodes: [], edges: [], warnings: [] });
    }
    if (path.endsWith("/knowledge-vault/search")) return json({ results: [] });
    if (path.endsWith("/host-observations")) return json({ observations: [] });
    if (path.endsWith("/campus")) {
      return json({
        contract: "naim-campus/1", epoch: "empty", revision: 1, full: true, totals: {},
        districts: [], plants: [], planes: [], removed: { districts: [], plants: [], planes: [] },
      });
    }
    if (path.endsWith("/model-library") || path.endsWith("/model-library/jobs")) {
      return json({ items: [], roots: [], nodes: [], jobs: [] });
    }
    if (path.endsWith("/model-library/huggingface-auth")) {
      return json({ connected: false, username: "" });
    }
    return json({ items: [], nodes: [], groups: [], skills: [] });
  });
}

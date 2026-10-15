import { test, expect } from "@playwright/test";
import axe from "axe-core";
import { readFile, mkdir } from "node:fs/promises";
import { join } from "node:path";
const raw = await readFile(new URL("../../../controller/src/training/training_workflow_catalog.inc", import.meta.url), "utf8");
const catalogue = JSON.parse(raw.slice(raw.indexOf("(") + 1, raw.lastIndexOf(")CATALOG")));
const gallery = process.env.NAIM_TRAINING_GALLERY;

async function fixture(page) {
  const drafts = []; const deliveries = []; const errors = []; const node = { node_name: "buildhost", session_state: "connected", storage_root: "/compute", capabilities: { storage_root: "/compute" }, capacity_summary: { gpu_count: 1 } };
  const prepared = { id: "prepared-version", output_name: "Verified English speech · v1", method: "dataset_prepare", status: "completed", created_at: "2026-10-15 10:00:00", training_config: {}, result: { inspection: { valid: true }, dataset_artifact: { version: "english-v1", storage_node_name: "store01", manifest_sha256: "abc" } } };
  let email = { email: "operator@example.com", configured: true, enabled: true, transport_ready: true, event_types: ["*"], severities: ["error", "critical"], recoveries: true };
  page.on("pageerror", (error) => errors.push(error.message));
  await page.route("**/api/v1/**", async (route) => {
    const url = new URL(route.request().url()); const path = url.pathname; const method = route.request().method();
    const reply = (data, status = 200) => route.fulfill({ status, contentType: "application/json", body: JSON.stringify(data) });
    if (path.endsWith("/stream")) return route.fulfill({ contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return reply({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (path.endsWith("/hostd/hosts")) return reply({ hosts: [node], items: [node] });
    if (path.endsWith("/host-observations")) return reply({ observations: [{ node_name: "buildhost", gpu_telemetry: { devices: [{ gpu_device: "0", name: "CUDA GPU", free_vram_mb: 95000 }] } }] });
    if (path.endsWith("/dashboard")) return reply({ plane: { total: 0 }, runtime: {}, rollout: {}, alerts: {} });
    if (path.endsWith("/model-library")) return reply({ items: [{ path: "/models/base", name: "Speech encoder", node_name: "buildhost" }], roots: [], nodes: [node] });
    if (path.endsWith("/training/presets")) return reply({ presets: [] });
    if (path.endsWith("/training/jobs")) return reply({ jobs: [prepared] });
    if (path.endsWith("/training/runs")) return reply({ runs: [] });
    if (path.endsWith("/training/blocks")) return reply(catalogue);
    if (path.endsWith("/training/drafts")) {
      if (method === "POST") { const draft = { ...route.request().postDataJSON(), id: `draft-${drafts.length + 1}`, revision: 1 }; drafts.unshift(draft); return reply({ draft }, 201); }
      return reply({ drafts });
    }
    if (path.includes("/training/drafts/")) {
      const [id, action] = path.split("/training/drafts/")[1].split("/"); const draft = drafts.find((d) => d.id === id);
      if (method === "PATCH") { const next = route.request().postDataJSON(); if (next.revision !== draft.revision) return reply({ message: "Draft changed" }, 409); Object.assign(draft, next, { revision: draft.revision + 1 }); return reply({ draft }); }
      if (action === "validate") return reply({ validation: { ok: false, errors: [{ block_id: "dataset", message: "Select a verified dataset version." }] } });
      return reply({ draft });
    }
    if (path.endsWith("/me/notifications/email/catalog")) return reply({ items: [{ id: "training.completed", category: "training", type: "completed" }] });
    if (path.endsWith("/me/notifications/email/deliveries")) return reply({ items: deliveries });
    if (path.endsWith("/me/notifications/email/test")) { deliveries.push({ id: "test", title: "Notification test", status: "pending", attempts: 0, created_unix: 1792051200 }); return reply({ status: "queued" }); }
    if (path.endsWith("/me/notifications/email")) { if (method === "PUT") email = { ...email, ...route.request().postDataJSON() }; return reply(email); }
    return reply({ items: [], nodes: [], groups: [], skills: [], events: [] });
  });
  await page.addInitScript(axe.source);
  return { drafts, errors };
}
async function screenshot(page, testInfo, name) {
  if (!gallery) return; await mkdir(gallery, { recursive: true }); await page.screenshot({ path: join(gallery, `${testInfo.project.name}-${name}.png`), fullPage: true });
}

test("workflow drafts, graph, touch editing and field explanations", async ({ page }, testInfo) => {
  const { drafts, errors } = await fixture(page);
  await page.goto("/?page=models&tab=training");
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Create speech workflow" }).click();
  await expect(page.getByLabel("Run name", { exact: true })).toHaveValue("Speech training");
  await page.getByRole("button", { name: "Graph", exact: true }).click();
  await expect(page.locator(".react-flow__node")).toHaveCount(6);
  await page.getByRole("button", { name: "Expand editor", exact: true }).click();
  await expect(page.getByRole("dialog", { name: "Expanded training editor", exact: true })).toBeVisible();
  await screenshot(page, testInfo, "workflow-graph");
  await page.getByRole("button", { name: "Exit expanded view", exact: true }).click();
  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
  await page.getByLabel("Execution node", { exact: true }).selectOption("buildhost");
  await page.getByRole("checkbox", { name: /GPU 0/ }).check();
  await page.getByLabel("Maximum duration", { exact: true }).fill("45");
  const explain = page.getByRole("button", { name: "Explain Maximum duration", exact: true });
  await explain.click();
  await expect(page.getByRole("dialog", { name: "Maximum duration explanation" })).toContainText("GPU-hours");
  await screenshot(page, testInfo, "workflow-help");
  await page.keyboard.press("Escape"); await expect(explain).toBeFocused();
  await page.getByRole("button", { name: "Save draft", exact: true }).click();
  await expect(page.getByRole("status").filter({ hasText: /^Saved$/ })).toBeVisible();
  expect(drafts[0].graph.nodes.find((n) => n.id === "training").settings.max_minutes).toBe(45);
  await page.reload(); await page.getByRole("button", { name: "New run", exact: true }).click();
  await page.getByRole("button", { name: "Steps", exact: true }).click();
  await page.locator(".wf-step").filter({ hasText: "Train model" }).click();
  await expect(page.getByLabel("Maximum duration", { exact: true })).toHaveValue("45");
  await page.getByRole("button", { name: "Check plan", exact: true }).click();
  await expect(page.getByRole("alert")).toContainText("Select a verified dataset version");
  await screenshot(page, testInfo, "workflow-validation");
  await page.getByRole("button", { name: "Add action", exact: true }).click();
  await page.getByLabel("Find an action").fill("compare");
  await page.getByRole("button", { name: /Compare results Compare measurements/ }).click();
  await expect(page.locator(".wf-inspector")).toContainText("Compare results");
  const width = await page.evaluate(() => ({ scroll: document.documentElement.scrollWidth, viewport: innerWidth }));
  expect(width.scroll).toBeLessThanOrEqual(width.viewport + 1);
  const violations = await page.evaluate(async () => (await axe.run(document.querySelector(".wf-workspace"), { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter((item) => ["serious", "critical"].includes(item.impact)));
  expect(violations).toEqual([]); expect(errors).toEqual([]);
});

test("recipient settings are visible in Settings and can queue a test", async ({ page }, testInfo) => {
  const { errors } = await fixture(page); await page.goto("/?page=settings");
  await expect(page.getByRole("heading", { name: "Email notifications", exact: true })).toBeVisible();
  await expect(page.getByLabel("Recipient email")).toHaveValue("operator@example.com");
  await page.getByRole("button", { name: "Send test email", exact: true }).click();
  await expect(page.locator(".email-notifications").getByRole("status")).toContainText("Test queued");
  await screenshot(page, testInfo, "email-settings"); expect(errors).toEqual([]);
});

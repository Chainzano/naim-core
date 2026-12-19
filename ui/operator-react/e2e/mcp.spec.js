import { expect, test } from "@playwright/test";
import axe from "axe-core";
import { mkdir } from "node:fs/promises";
import { join } from "node:path";

async function fixture(page, role = "admin") {
  const modules = { system: "System and nodes", planes: "Planes", models: "Model Library", training: "Training", storage: "Storage and datasets", knowledge: "Knowledge Vault", skills: "Skills Factory", events: "Jobs and events", nodes: "Node management", chat: "Chat with planes", delegation: "Delegated tasks", notifications: "Notification history" };
  const keys = [{ id: "key-one", owner_user_id: 1, name: "Research model", model: "External model A", enabled: true, revoked: false, expires_at_unix: 0, gpu_limit_hours: .25, permissions: { training: { read: true, manage: true }, models: { read: true } }, model_delete: "training", revision: 1, usage: { used_gpu_ms: 120000, reserved_gpu_ms: 60000 }, last_used_at_unix: 1792560000 }];
  const changes = [];
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (data, status = 200) => route.fulfill({ status, contentType: "application/json", body: JSON.stringify(data) });
    if (path.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { id: 1, username: "operator", role } });
    if (path.endsWith("/mcp/catalog")) return json({ modules, owner_user_id: 1, owner_role: role });
    if (path.endsWith("/mcp/keys")) {
      if (route.request().method() === "POST") {
        const body = route.request().postDataJSON(); changes.push({ action: "issue", body });
        const key = { ...body, id: "key-two", owner_user_id: 1, revoked: false, revision: 1, usage: { used_gpu_ms: 0, reserved_gpu_ms: 0 } }; keys.push(key);
        return json({ key, secret: "naim_mcp_fixture_only_not_a_real_key" }, 201);
      }
      return json({ keys });
    }
    if (path.includes("/mcp/keys/")) {
      const [id, action] = path.split("/mcp/keys/")[1].split("/");
      const key = keys.find((item) => item.id === id);
      if (action === "impact") return json({ active_runs: [{ id: "run-one", name: "Speech quality check", status: "running" }] });
      if (action === "audit") return json({ items: [{ id: 1, operation: "training.start", status: 202, at_unix: 1792560000 }] });
      const body = route.request().postDataJSON(); changes.push({ action: action || "update", id, body });
      if (action === "revoke") { key.revoked = true; key.enabled = false; }
      else if (!action) Object.assign(key, body);
      key.revision++;
      return json({ key, ...(action === "rotate" ? { secret: "naim_mcp_fixture_rotated_not_real" } : {}) });
    }
    return json({ items: [], nodes: [], planes: [], observations: [], events: [], jobs: [], presets: [] });
  });
  await page.addInitScript(axe.source);
  await page.goto("/access#access-keys");
  await expect(page.getByRole("heading", { name: "MCP connections" })).toBeVisible();
  return { keys, changes };
}

test("MCP key creation, permissions and stop confirmation", async ({ page }, testInfo) => {
  const state = await fixture(page);
  const errors = []; page.on("pageerror", (error) => errors.push(error.message));
  await page.getByRole("button", { name: "Create key", exact: true }).click();
  const form = page.locator(".mcp-key-editor");
  await form.getByLabel("Name", { exact: true }).fill("Training model");
  await form.getByLabel("Model", { exact: true }).fill("External model B");
  await form.getByLabel("GPU-hour limit").fill("0.25");
  await form.getByRole("checkbox", { name: "Training: read", exact: true }).check();
  await form.getByRole("checkbox", { name: "Training: manage", exact: true }).check();
  await form.getByLabel("Model deletion", { exact: true }).selectOption("training");
  await form.getByRole("button", { name: "Create key", exact: true }).click();
  await expect(form.getByText("Copy this secret now", { exact: true })).toBeVisible();
  expect(state.changes[0].body.permissions.training).toEqual({ read: true, manage: true });
  await form.getByRole("button", { name: "Hide secret" }).click();
  await expect(form.getByText("naim_mcp_fixture_only_not_a_real_key", { exact: true })).toHaveCount(0);
  await form.getByRole("checkbox", { name: "Training: manage", exact: true }).uncheck();
  await form.getByRole("button", { name: "Save permissions", exact: true }).click();
  const dialog = page.getByRole("dialog");
  await expect(dialog.getByRole("heading", { name: "Stop access and unfinished runs?" })).toBeVisible();
  await expect(dialog.getByText("Speech quality check · running")).toBeVisible();
  await dialog.getByRole("button", { name: "Cancel", exact: true }).click();
  expect(state.changes.filter((item) => item.action === "update")).toHaveLength(0);
  await form.getByRole("button", { name: "Save permissions", exact: true }).click();
  await dialog.getByRole("button", { name: "Confirm", exact: true }).click();
  await expect(page.getByRole("status").filter({ hasText: "MCP permissions saved." })).toBeVisible();
  await form.getByRole("button", { name: "Rotate key", exact: true }).click();
  await expect(dialog.getByRole("heading", { name: "Rotate this key?" })).toBeVisible();
  await page.keyboard.press("Escape"); await expect(dialog).not.toBeVisible();
  await form.getByRole("button", { name: "Show activity", exact: true }).click();
  await expect(form.getByText("training.start", { exact: true })).toBeVisible();
  const report = await page.evaluate(async () => window.axe.run(document.querySelector(".mcp-settings"), { runOnly: ["wcag2a", "wcag2aa", "wcag21aa"] }));
  expect(report.violations).toEqual([]);
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth)).toBe(true);
  expect(errors).toEqual([]);
  if (process.env.NAIM_MCP_REVIEW_DIR) {
    await mkdir(process.env.NAIM_MCP_REVIEW_DIR, { recursive: true });
    await page.screenshot({ path: join(process.env.NAIM_MCP_REVIEW_DIR, `${testInfo.project.name}-settings.png`), fullPage: true });
  }
});

test("ordinary users cannot enable management outside their NAIM role", async ({ page }) => {
  await fixture(page, "user");
  await page.getByRole("button", { name: "Create key", exact: true }).click();
  await expect(page.getByRole("checkbox", { name: "Training: manage", exact: true })).toBeDisabled();
  await expect(page.getByRole("checkbox", { name: "Knowledge Vault: manage", exact: true })).toBeDisabled();
  await expect(page.getByRole("checkbox", { name: "Knowledge Vault: read", exact: true })).toBeEnabled();
  for (const module of ["Node management", "Notification history"]) {
    await expect(page.getByRole("checkbox", { name: `${module}: manage`, exact: true })).toBeDisabled();
  }
  for (const module of ["Chat with planes", "Delegated tasks"]) {
    await expect(page.getByRole("checkbox", { name: `${module}: manage`, exact: true })).toBeEnabled();
  }
});

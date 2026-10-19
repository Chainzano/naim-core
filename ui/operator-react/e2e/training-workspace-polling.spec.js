import { expect, test } from "@playwright/test";
import { readFile } from "node:fs/promises";

test("opening the editor stops hidden history and job streams, and History refreshes on return", async ({ page }) => {
  const calls = new Map();
  const job = { id: "saved-job", output_name: "Completed source", status: "completed", method: "dataset_prepare", node_name: "store01" };
  await page.clock.install();
  await page.route("**/api/v1/**", async route => {
    const path = new URL(route.request().url()).pathname;
    calls.set(path, (calls.get(path) || 0) + 1);
    const json = value => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(value) });
    if (path.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (path.endsWith("/training/runs")) return json({ runs: [{ ...job, kind: "job" }] });
    if (path.endsWith("/training/jobs")) return json({ jobs: [] });
    if (path.endsWith("/training/jobs/saved-job")) return json({ job });
    if (/\/saved-job\/(metrics|logs|events)$/.test(path)) return json({ events: [] });
    if (path.endsWith("/training/blocks")) {
      const source = await readFile(new URL("../../../controller/src/training/training_workflow_catalog.inc", import.meta.url), "utf8");
      return json(JSON.parse(source.slice(source.indexOf("(") + 1, source.lastIndexOf(")CATALOG"))));
    }
    return json({ items: [], nodes: [], jobs: [], observations: [], events: [], plans: [], drafts: [], artifacts: [], datasets: [], models: [] });
  });
  await page.goto("/?page=models&tab=training");
  await page.locator(".training-run-list").getByRole("button").click();
  await expect(page.getByRole("region", { name: "Run activity", exact: true })).toBeVisible();
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await expect(page.getByRole("button", { name: "Create empty workflow", exact: true })).toBeVisible();
  const watched = [...calls.keys()].filter(path => path.endsWith("/training/runs") || path.includes("/training/jobs/saved-job"));
  const before = Object.fromEntries(watched.map(path => [path, calls.get(path)]));
  await page.clock.fastForward(15000);
  expect(Object.fromEntries(watched.map(path => [path, calls.get(path)]))).toEqual(before);
  await page.getByRole("button", { name: "History", exact: true }).click();
  await expect.poll(() => calls.get("/api/v1/training/runs")).toBeGreaterThan(before["/api/v1/training/runs"]);
  await expect.poll(() => calls.get("/api/v1/training/jobs/saved-job")).toBeGreaterThan(before["/api/v1/training/jobs/saved-job"]);
});

import { expect, test } from "@playwright/test";
import axe from "axe-core";
import { mkdir } from "node:fs/promises";
import { join } from "node:path";

test("speech setup selects two GPUs, controls a run, and remains usable at each viewport", async ({ page }, testInfo) => {
  const errors = [];
  page.on("pageerror", (error) => errors.push(error.message));
  const requests = [];
  const gpus = [0, 3].map((index) => ({ index, uuid: `GPU-test-${index}`, name: "RTX PRO 6000",
    total_vram_mb: 97887, free_vram_mb: 95000, utilization_percent: 0 }));
  const node = { node_name: "buildhost", session_state: "connected", capacity_summary: { gpu_count: 4 } };
  const job = { id: "ctc-test", output_name: "Speech reader · UI fixture", node_name: "buildhost", method: "ctc_head",
    runner_profile: "hf-audio-ctc", status: "running", phase: "running", output_root: "/storage/training/ctc-test",
    latest_heartbeat: { ts: Math.floor(Date.now() / 1000) } };
  const measured = [1, 2, 3, 4].map((step) => ({ sequence: step, payload: { step, loss: 7 / step, elapsed_seconds: step * 10 } }));
  await page.route("**/api/v1/**", async (route) => {
    const url = new URL(route.request().url());
    const path = url.pathname;
    const json = (data) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(data) });
    if (path.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (path.endsWith("/hostd/hosts")) return json({ hosts: [node], items: [node] });
    if (path.endsWith("/host-observations")) return json({ observations: [{ node_name: "buildhost", status: "idle", gpu_telemetry: { devices: gpus } }] });
    if (path.endsWith("/dashboard")) return json({ plane: { total: 0 }, runtime: {}, rollout: {}, alerts: {} });
    if (path.endsWith("/model-library")) return json({ items: [], roots: [], nodes: [node] });
    if (path.endsWith("/training/presets")) return json({ presets: [] });
    if (path.endsWith("/training/jobs")) {
      if (route.request().method() === "POST") { requests.push(route.request().postDataJSON()); return json({ job }); }
      return json({ jobs: [job] });
    }
    if (path.endsWith("/training/jobs/ctc-test")) return json({ job });
    if (path.endsWith("/training/jobs/ctc-test/metrics")) return json({ events: measured.filter((item) => item.sequence > Number(url.searchParams.get("after") || 0)) });
    if (path.endsWith("/training/jobs/ctc-test/stop")) { job.status = "stopping"; return json({ job }); }
    if (path.endsWith("/training/preflight")) return json({ preflight: { ok: true, checks: [{ severity: "info", message: "UI fixture: node inputs are checked before launch." }] } });
    if (path.endsWith("/training/datasets/inspect")) return json({ inspection: { ok: true, dataset_summary: { total_rows: 2500, format: "speech_jsonl" } } });
    return json({ items: [], nodes: [], groups: [], skills: [], events: [] });
  });
  await page.addInitScript(axe.source);
  await page.goto("/?page=models");
  await page.getByRole("tab", { name: /^Training/ }).click();
  await expect(page.getByRole("heading", { name: "New training run" })).toBeVisible();
  const gallery = process.env.NAIM_TRAINING_GALLERY;
  async function screenshot(name) {
    if (gallery) { await mkdir(gallery, { recursive: true }); await page.screenshot({ path: join(gallery, `${testInfo.project.name}-${name}.png`), fullPage: true }); }
    const overflow = await page.evaluate(() => document.documentElement.scrollWidth - innerWidth);
    expect(overflow).toBeLessThanOrEqual(1);
    const findings = await page.evaluate(async () => (await axe.run(document.querySelector(".training-workspace"), { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter((item) => ["serious", "critical"].includes(item.impact)));
    expect(findings).toEqual([]);
  }
  await page.getByRole("combobox", { name: "Task", exact: true }).selectOption("hf-audio-ctc");
  await screenshot("goal");
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByLabel("Base model on the training node").fill("/models/embeddinggemma-2");
  await screenshot("model");
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByLabel("Dataset manifest on the training node").fill("/datasets/fleurs/train.jsonl");
  await page.getByRole("button", { name: "Inspect dataset", exact: true }).click();
  await screenshot("dataset");
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByRole("combobox", { name: "Training node", exact: true }).selectOption("buildhost");
  await page.getByRole("checkbox", { name: /GPU 0/ }).check();
  await page.getByRole("checkbox", { name: /GPU 3/ }).check();
  await page.getByLabel("Output directory on the training node").fill("/storage/training/ctc-test");
  await screenshot("resources");
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByRole("button", { name: "Start training", exact: true }).click();
  await expect(page.getByRole("button", { name: "Stop and save", exact: true })).toBeEnabled();
  expect(requests.at(-1).training_config.gpu_ids).toEqual(["GPU-test-0", "GPU-test-3"]);
  expect(requests.at(-1).runner_profile).toBe("hf-audio-ctc");
  await screenshot("running");
  await page.getByRole("button", { name: "Stop and save", exact: true }).click();
  job.status = "stopped"; job.phase = "stopped";
  await expect(page.getByRole("button", { name: "Resume", exact: true })).toBeEnabled({ timeout: 10000 });
  await screenshot("stopped");
  expect(errors).toEqual([]);
});

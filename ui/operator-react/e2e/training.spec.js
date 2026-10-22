import { expect, test } from "@playwright/test";
import axe from "axe-core";
import { mkdir, readFile } from "node:fs/promises";
import { join } from "node:path";

function trainingRunFixture(plans = []) {
  return async (route, jobs) => {
    const path = new URL(route.request().url()).pathname;
    if (!path.includes("/training/runs")) return false;
    const method = route.request().method();
    const reply = (data) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(data) });
    const project = (plan) => {
      const stages = plan.stages.map((stage) => {
        const job = jobs.find((item) => item.id === stage.job_ids.at(-1));
        return { ...stage, job, job_id: stage.job_ids.at(-1), status: job?.status || stage.manual_status || "pending" };
      });
      const completed = stages.filter((stage) => stage.status === "completed").length;
      const active = stages.find((stage) => ["running", "queued", "stopping"].includes(stage.status));
      return { ...plan, kind: "run", stages, completed_stages: completed, total_stages: stages.length,
        status: plan.control === "stopped" ? active ? "stopping" : "stopped" : completed === stages.length ? "completed" : active?.status || "queued",
        phase: active?.label || "Waiting for the next stage" };
    };
    if (path.endsWith("/runs")) {
      if (method === "POST") {
        const body = route.request().postDataJSON();
        const plan = { ...body, id: body.id || `cycle-${plans.length + 1}`, control: "running", created_at: "2026-10-15 10:00:00" };
        plans.push(plan); await reply({ run: project(plan) });
      } else {
        const members = new Set(plans.flatMap((plan) => plan.stages.filter((stage) => !stage.reused).flatMap((stage) => stage.job_ids)));
        await reply({ runs: [...plans.map(project), ...jobs.filter((job) => !members.has(job.id)).map((job) => ({ ...job, kind: "job" }))] });
      }
      return true;
    }
    const [id, action, key] = path.split("/training/runs/")[1].split("/");
    const plan = plans.find((item) => item.id === id);
    if (method === "PATCH") {
      const stage = plan.stages.find((item) => item.key === key);
      const body = route.request().postDataJSON();
      if (body.job_id) stage.job_ids.push(body.job_id);
      if (body.status) stage.manual_status = body.status;
    }
    if (action === "stop" || action === "resume") {
      plan.control = action === "stop" ? "stopped" : "running";
      for (const stage of plan.stages) {
        if (stage.reused) continue;
        const job = jobs.find((item) => item.id === stage.job_ids.at(-1));
        if (job && ["running", "queued", "stopping", "stopped", "failed"].includes(job.status)) job.status = action === "stop" ? "stopping" : "queued";
      }
    }
    await reply({ run: project(plan) }); return true;
  };
}

test.use({ locale: "en-US", timezoneId: "Europe/Bratislava" });

test("run status checkboxes and name search combine while progress updates in the open log", async ({ page }, testInfo) => {
  test.setTimeout(60000);
  const jobs = ["queued", "running", "stopping", "stopped", "completed", "failed"].map((status) => ({
    id: `run-${status}`, output_name: `${status === "completed" ? "Reader" : "Source"} ${status} · UI fixture`,
    status, phase: status, method: "dataset_prepare", node_name: "storage-fixture",
    latest_heartbeat: { ts: Date.UTC(2026, 9, 15, 10, 42, 38) / 1000 }, training_config: { max_runtime_seconds: 1000 } }));
  const now = Date.UTC(2026, 9, 15, 10, 42, 38) / 1000;
  jobs[1].assignment_progress = { phase: "verifying-input-archive", title: "Checking input archive",
    detail: "Checking SHA-256 for dataset.tar from storage node store01.", bytes_done: 2 ** 33, bytes_total: 2 ** 34 };
  const metrics = [{ sequence: 2, payload: { ts: now, elapsed_seconds: 10, prepared_recordings: 1234 } }];
  const events = [{ sequence: 1, payload: { ts: now, phase: "downloading", file: "en/train-00001.parquet" } }];
  const errors = [];
  page.on("pageerror", (error) => errors.push(error.message));
  const runFixture = trainingRunFixture();
  await page.route("**/api/v1/**", async (route) => {
    const url = new URL(route.request().url());
    const name = url.pathname;
    if (await runFixture(route, jobs)) return;
    const json = (value) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(value) });
    if (name.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (name.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (name.endsWith("/training/blocks")) {
      const raw=await readFile(new URL("../../../controller/src/training/training_workflow_catalog.inc",import.meta.url),"utf8");
      return json(JSON.parse(raw.slice(raw.indexOf("(")+1,raw.lastIndexOf(")CATALOG"))));
    }
    if (name.endsWith("/training/plans")) return json({plans:[]});
    if (name.endsWith("/training/resources")) return json({artifacts:[],datasets:[],models:[]});
    if (name.endsWith("/training/jobs")) return json({ jobs });
    if (name.endsWith("/training/jobs/run-running")) return json({ job: jobs[1] });
    if (name.endsWith("/run-running/metrics")) return json({ events: metrics.filter((item) => item.sequence > Number(url.searchParams.get("after") || 0)) });
    if (name.endsWith("/run-running/events")) return json({ events: events.filter((item) => item.sequence > Number(url.searchParams.get("after") || 0)) });
    if (/\/training\/jobs\/[^/]+$/.test(new URL(route.request().url()).pathname)) return route.fulfill({ status: 404, contentType: "application/json", body: '{"message":"job not found"}' });
    return json({ items: [], nodes: [], presets: [], observations: [], events: [], jobs: [] });
  });
  await page.addInitScript(axe.source);
  await page.goto("/?page=models");
  await page.getByRole("tab", { name: /^Training/ }).click();
  await expect(page.getByRole("heading", { name: "New training run" })).not.toBeVisible();
  await expect(page.getByRole("button", { name: "Job setup", exact: true })).toHaveCount(0);
  await page.getByRole("button", { name: "New run", exact: true }).click();
  await expect(page.getByRole("button", { name: "Create empty workflow", exact: true })).toBeVisible();
  await page.getByRole("button", { name: "History", exact: true }).click();
  const list = page.locator(".training-run-list");
  const filter = page.getByRole("group", { name: "Status", exact: true });
  await expect(list.locator("article")).toHaveCount(6);
  await filter.getByLabel("All", { exact: true }).uncheck();
  await expect(page.getByText("No runs match these filters.")).toBeVisible();
  await filter.getByLabel("Running", { exact: true }).check();
  await filter.getByLabel("Completed", { exact: true }).check();
  await expect(list.locator("article")).toHaveCount(2);
  await expect(filter.getByLabel("All", { exact: true })).toHaveJSProperty("indeterminate", true);
  await page.getByLabel("Search runs", { exact: true }).fill("  rEaDeR  ");
  await expect(list.locator("article")).toHaveCount(1);
  await expect(list).toContainText("Reader completed");
  await page.getByLabel("Search runs", { exact: true }).fill("run-running");
  await list.getByRole("button").click();
  const activity = page.getByRole("region", { name: "Run activity", exact: true });
  await expect(activity).toContainText("Checking input archive");
  await expect(activity).toContainText("8.00 / 16.00 GiB");
  await expect(page.getByRole("region", { name: "Run progress", exact: true })).toContainText("50.0% of input archive checked");
  if (process.env.NAIM_TRAINING_GALLERY) await page.screenshot({ path: join(process.env.NAIM_TRAINING_GALLERY,
    `${testInfo.project.name}-archive-verification-fixture.png`), fullPage: true });
  jobs[1].assignment_progress = { phase: "publishing", files_done: 7500, files_total: 10000,
    bytes_done: 3 * 1024 ** 3, bytes_total: 4 * 1024 ** 3, reused_payload_files: 6000,
    transfer_bytes_per_second: 25 * 1024 ** 2, active_batches: 2, publication_elapsed_seconds: 65, ts: now + 1 };
  await expect(activity).toContainText("Saving checked results to storage", { timeout: 10000 });
  await expect(activity).toContainText("7,500 / 10,000");
  await expect(activity).toContainText("25.0 MiB/s");
  await expect(page.getByRole("region", { name: "Run progress", exact: true })).toContainText("75.0% of output files saved and checked");
  if (process.env.NAIM_TRAINING_GALLERY) await page.screenshot({ path: join(process.env.NAIM_TRAINING_GALLERY,
    `${testInfo.project.name}-batch-publication-fixture.png`), fullPage: true });
  delete jobs[1].assignment_progress;
  await expect(activity).toContainText("en/train-00001.parquet", { timeout: 10000 });
  await expect(activity.locator("pre")).toContainText('"prepared_recordings":1234');
  await expect(activity.locator("pre")).toContainText("12:42:38");
  await expect(page.locator(".training-details")).toContainText("Heartbeat: 12:42:38");
  await expect(page.locator(".training-details")).not.toContainText(/\b(?:AM|PM)\b/);
  metrics.push({ sequence: 4, payload: { ts: now + 5, elapsed_seconds: 15, prepared_recordings: 2345 } });
  const nextFile = `en/${"0123456789abcdef".repeat(8)}/train-00002.parquet`;
  events.push({ sequence: 3, payload: { ts: now + 5, phase: "preparing", file: nextFile } });
  await expect(activity.locator("pre")).toContainText('"prepared_recordings":2345', { timeout: 10000 });
  await expect(activity).toContainText(nextFile);
  expect(await page.evaluate(() => document.documentElement.scrollWidth)).toBeLessThanOrEqual(
    await page.evaluate(() => document.documentElement.clientWidth));
  await expect(activity.locator("pre")).toContainText('"prepared_recordings":1234');
  if (process.env.NAIM_TRAINING_GALLERY) await page.screenshot({ path: join(process.env.NAIM_TRAINING_GALLERY,
    `${testInfo.project.name}-run-filters-live-log-fixture.png`), fullPage: true });
  await page.getByLabel("Search runs", { exact: true }).fill("missing");
  await expect(list.locator("article")).toHaveCount(0);
  await expect(activity).toBeVisible();
  await page.getByLabel("Search runs", { exact: true }).fill("");
  await filter.getByLabel("All", { exact: true }).check();
  await expect(list.locator("article")).toHaveCount(6);
  const findings = await page.evaluate(async () => (await axe.run(document.querySelector(".training-workspace"),
    { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter((item) => ["serious", "critical"].includes(item.impact)));
  expect(findings).toEqual([]);
  expect(await page.evaluate(() => document.documentElement.scrollWidth - innerWidth)).toBeLessThanOrEqual(1);
  expect(errors).toEqual([]);
});

test("one cycle retains prepared data, stage attempts and pending device checks", async ({ page }, testInfo) => {
  const jobs = [
    { id: "data-stage", output_name: "Prepared speech", method: "dataset_prepare", status: "completed", phase: "completed", training_config: {}, result: { inspection: { valid: true } } },
    { id: "features-failed", output_name: "Feature attempt 1", method: "ctc_cache", status: "failed", phase: "failed", training_config: {}, error_message: "Download interrupted" },
    { id: "features-stage", output_name: "Feature attempt 2", method: "ctc_cache", status: "running", phase: "caching", training_config: {} }
  ];
  const plans = [{ id: "speech-cycle", output_name: "Mixed speech cycle · UI fixture", control: "running", created_at: "2026-10-15 08:00:00", stages: [
    { key: "dataset", label: "Prepare speech data", job_ids: ["data-stage"] },
    { key: "features", label: "Calculate audio features", job_ids: ["features-failed", "features-stage"] },
    { key: "reader", label: "Train reader", job_ids: ["future-reader"] },
    { key: "device", label: "Validate on gpu01", manual: true, job_ids: [] }
  ] }];
  const runFixture = trainingRunFixture(plans);
  await page.route("**/api/v1/**", async (route) => {
    const url = new URL(route.request().url()); const path = url.pathname;
    const json = (data) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(data) });
    if (await runFixture(route, jobs)) return;
    if (path.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (path.endsWith("/training/jobs")) return json({ jobs });
    const job = jobs.find((item) => path.endsWith(`/jobs/${item.id}`));
    if (job) return json({ job });
    if (path.endsWith("/features-stage/metrics")) return json({ events: Number(url.searchParams.get("after")) ? [] : [
      { sequence: 20, payload: { ts: 1792064880, cached_recordings: 128, cached_audio_hours: .37, elapsed_seconds: 226.169 } }] });
    if (/\/training\/jobs\/[^/]+$/.test(new URL(route.request().url()).pathname)) return route.fulfill({ status: 404, contentType: "application/json", body: '{"message":"job not found"}' });
    return json({ items: [], nodes: [], groups: [], presets: [], observations: [], events: [] });
  });
  await page.addInitScript(axe.source);
  await page.goto("/?page=models");
  await page.getByRole("tab", { name: /^Training/ }).click();
  await expect(page.locator(".training-run-list article")).toHaveCount(1);
  await page.getByRole("button", { name: /Mixed speech cycle/ }).click();
  const cycle = page.getByRole("region", { name: "Training cycle", exact: true });
  await expect(cycle.getByRole("progressbar", { name: "Completed stages" })).toHaveAttribute("value", "1");
  await expect(page.getByRole("combobox", { name: "Execution attempt" })).toHaveValue("features-stage");
  await expect(page.getByRole("region", { name: "Run activity" })).toContainText("128");
  await page.getByRole("combobox", { name: "Execution attempt" }).selectOption("features-failed");
  await expect(cycle.getByRole("alert")).toHaveText("Download interrupted");
  await page.getByRole("combobox", { name: "Execution attempt" }).selectOption("features-stage");
  const gallery = process.env.NAIM_TRAINING_GALLERY;
  const shot = async (name) => { if (gallery) await page.screenshot({ path: join(gallery, `${testInfo.project.name}-cycle-${name}.png`), fullPage: true }); };
  await shot("running");
  await cycle.getByRole("button", { name: "Stop and save" }).click();
  jobs[2].status = "stopped";
  await expect(cycle.getByRole("button", { name: "Resume", exact: true })).toBeEnabled({ timeout: 10000 });
  await shot("stopped");
  await cycle.getByRole("button", { name: "Resume", exact: true }).click();
  expect(jobs[0].status).toBe("completed");
  jobs[2].status = "completed";
  await expect(cycle.getByRole("progressbar", { name: "Completed stages" })).toHaveAttribute("value", "2", { timeout: 10000 });
  await cycle.getByRole("button", { name: /Train reader/ }).click();
  await expect(cycle).toContainText("This stage has not started.");
  await cycle.getByRole("button", { name: /Validate on gpu01/ }).click();
  await expect(cycle).toContainText("Checks run on the target device.");
  await shot("pending-validation");
  expect(await page.evaluate(() => document.documentElement.scrollWidth - innerWidth)).toBeLessThanOrEqual(1);
  expect(await page.evaluate(async () => (await axe.run(document.querySelector(".training-workspace"), { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter((item) => ["serious", "critical"].includes(item.impact)))).toEqual([]);
});

import { expect, test } from "@playwright/test";
import axe from "axe-core";
import { mkdir } from "node:fs/promises";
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

test("speech setup selects two GPUs, controls a run, and remains usable at each viewport", async ({ page }, testInfo) => {
  const errors = [];
  page.on("pageerror", (error) => errors.push(error.message));
  const requests = [];
  const gpus = [0, 3].map((index) => ({ gpu_device: String(index), name: "RTX PRO 6000",
    total_vram_mb: 97887, free_vram_mb: 95000, gpu_utilization_pct: 0 }));
  const node = { node_name: "buildhost", session_state: "connected", capacity_summary: { gpu_count: 4 } };
  const job = { id: "ctc-test", output_name: "Speech reader · UI fixture", node_name: "buildhost", method: "ctc_head",
    runner_profile: "hf-audio-ctc", status: "running", phase: "running", output_root: "/storage/training/ctc-test", result: { gpu_budget_used_hours: .25, model_selection: { selected_step: 1 } },
    training_config: { max_runtime_seconds: 1000, gpu_budget_hours: 16, dataset_sources: [
      { name: "librispeech", sampling_weight: .5, dataset_artifact: { version: "libri-fixture-v1" } },
      { name: "voxpopuli", sampling_weight: .45, dataset_artifact: { version: "vox-fixture-v1" } },
      { name: "fleurs", sampling_weight: .05, dataset_artifact: { version: "fleurs-fixture-v2" } }] }, latest_heartbeat: { ts: Math.floor(Date.now() / 1000) } };
  const measured = [1, 2, 3, 4].map((step) => ({ sequence: step, payload: {
    step, loss: 7 / step, eval_librispeech_wer: .08, eval_voxpopuli_wer: .18, eval_fleurs_wer: .20, gpu_budget_used_hours: .75, elapsed_seconds: step * 10, progress_percent: 0.0001 } }));
  const runFixture = trainingRunFixture();
  await page.route("**/api/v1/**", async (route) => {
    const url = new URL(route.request().url());
    const path = url.pathname;
    if (await runFixture(route, [job])) return;
    const json = (data) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(data) });
    if (path.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (path.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (path.endsWith("/hostd/hosts")) return json({ hosts: [node], items: [node] });
    if (path.endsWith("/host-observations")) return json({ observations: [{ node_name: "buildhost", status: "idle", gpu_telemetry: { devices: gpus } }] });
    if (path.endsWith("/dashboard")) return json({ plane: { total: 0 }, runtime: {}, rollout: {}, alerts: {} });
    if (path.endsWith("/model-library")) return json({ items: [], roots: [], nodes: [node] });
    if (path.endsWith("/training/presets")) return json({ presets: [] });
    if (path.endsWith("/training/jobs")) {
      if (route.request().method() === "POST") { const body = route.request().postDataJSON(); requests.push(body); job.id = body.id; return json({ job }); }
      return json({ jobs: [job] });
    }
    if (path.endsWith(`/training/jobs/${job.id}`)) return json({ job });
    if (path.endsWith(`/training/jobs/${job.id}/metrics`)) return json({ events: measured.filter((item) => item.sequence > Number(url.searchParams.get("after") || 0)) });
    if (path.endsWith(`/training/jobs/${job.id}/stop`)) { job.status = "stopping"; return json({ job }); }
    if (path.endsWith("/training/preflight")) return json({ preflight: { ok: true, checks: [{ severity: "info", message: "UI fixture: node inputs are checked before launch." }] } });
    if (path.endsWith("/training/datasets/inspect")) return json({ inspection: { ok: true, dataset_summary: { total_rows: 2500, format: "speech_jsonl" } } });
    if (/\/training\/jobs\/[^/]+$/.test(new URL(route.request().url()).pathname)) return route.fulfill({ status: 404, contentType: "application/json", body: '{"message":"job not found"}' });
    return json({ items: [], nodes: [], groups: [], skills: [], events: [] });
  });
  await page.addInitScript(axe.source);
  await page.goto("/?page=models");
  await page.getByRole("tab", { name: /^Training/ }).click();
  await page.getByRole("button", { name: "Job setup", exact: true }).click();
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
  expect(requests.at(-1).training_config.gpu_ids).toEqual(["0", "3"]);
  expect(requests.at(-1).runner_profile).toBe("hf-audio-ctc");
  await expect(page.getByRole("progressbar", { name: "Training stage progress", exact: true })).toHaveAttribute("value", "4");
  await expect(page.getByRole("region", { name: "Stage progress", exact: true })).toContainText("4.0% of the time limit");
  await expect(page.getByRole("region", { name: "Dataset mixture", exact: true })).toContainText("50.0%");
  await expect(page.getByRole("region", { name: "Dataset mixture", exact: true })).toContainText("18.00%");
  await expect(page.getByRole("region", { name: "Dataset mixture", exact: true })).toContainText("0.750 / 16 h");
  await screenshot("running");
  await page.getByRole("button", { name: "Stop and save", exact: true }).click();
  job.status = "stopped"; job.phase = "stopped";
  await expect(page.getByRole("button", { name: "Resume", exact: true })).toBeEnabled({ timeout: 10000 });
  await screenshot("stopped");
  job.status = "completed"; job.phase = "completed"; job.result = { gpu_budget_used_hours: .75, elapsed_seconds: 40, step: 4, model_selection: { selected_step: 2 } };
  await expect(page.getByRole("progressbar", { name: "Training stage progress", exact: true })).toHaveAttribute("value", "100", { timeout: 10000 });
  await screenshot("completed");
  expect(errors).toEqual([]);
});

test("a verified storage version is selected before speech training", async ({ page }, testInfo) => {
  const prepared = { id: "prepared-ui-fixture", method: "dataset_prepare", status: "completed", phase: "completed",
    node_name: "storage-fixture", output_name: "English dataset · UI fixture", result: {
      dataset_path: "/storage/datasets/english-v1", dataset_artifact: { version: "english-v1-ui-fixture",
        storage_node_name: "storage-fixture", archive_path: "/storage/datasets/english-v1/package/dataset.tar",
        archive_sha256: "a".repeat(64), manifest_sha256: "b".repeat(64) },
      inspection: { valid: true, word_count: 229457, splits: { train: { rows: 280000, hours: 960, oov_rate: 0.001 },
        validation: { rows: 5500, hours: 10.5, oov_rate: 0.002 }, test: { rows: 5500, hours: 10.5, oov_rate: 0.002 } } } } };
  prepared.result.dataset_sources = [
    { name: "libri", sampling_weight: .5, storage_dataset_root: "/storage/datasets/libri", dataset_artifact: { version: "libri-v1" } },
    { name: "vox", sampling_weight: .45, storage_dataset_root: "/storage/datasets/vox", dataset_artifact: { version: "vox-v1" } },
    { name: "fleurs", sampling_weight: .05, storage_dataset_root: "/storage/datasets/fleurs", dataset_artifact: { version: "fleurs-v2" } }];
  const inspectionRequests = [];
  const nodes = [{ node_name: "compute-fixture", storage_root: "/compute", session_state: "connected" },
    { node_name: "storage-fixture", storage_root: "/storage", session_state: "connected" }];
  const errors = [];
  page.on("pageerror", (error) => errors.push(error.message));
  const runFixture = trainingRunFixture();
  await page.route("**/api/v1/**", async (route) => {
    const name = new URL(route.request().url()).pathname;
    if (await runFixture(route, [prepared])) return;
    const json = (data) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(data) });
    if (name.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (name.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (name.endsWith("/hostd/hosts")) return json({ hosts: nodes, items: nodes });
    if (name.endsWith("/model-library")) return json({ items: [], roots: [], nodes });
    if (name.endsWith("/training/jobs")) return json({ jobs: [prepared] });
    if (name.endsWith("/training/jobs/prepared-ui-fixture")) return json({ job: prepared });
    if (name.endsWith("/training/datasets/inspect")) { inspectionRequests.push(route.request().postDataJSON()); return json({ inspection: { valid: true } }); }
    if (/\/training\/jobs\/[^/]+$/.test(new URL(route.request().url()).pathname)) return route.fulfill({ status: 404, contentType: "application/json", body: '{"message":"job not found"}' });
    return json({ items: [], nodes: [], groups: [], skills: [], events: [], presets: [], observations: [] });
  });
  await page.addInitScript(axe.source);
  await page.goto("/?page=models");
  await page.getByRole("tab", { name: /^Training/ }).click();
  await page.getByRole("button", { name: "Job setup", exact: true }).click();
  await page.getByRole("combobox", { name: "Task", exact: true }).selectOption("hf-audio-ctc");
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByRole("combobox", { name: "Training node", exact: true }).selectOption("compute-fixture");
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByRole("combobox", { name: "Dataset location", exact: true }).selectOption("storage");
  await page.getByRole("combobox", { name: "Verified dataset version", exact: true }).selectOption(prepared.id);
  await expect(page.getByRole("region", { name: "Verified dataset", exact: true })).toContainText("Stored on storage-fixture");
  await expect(page.getByLabel("Working cache on the training node", { exact: true })).toHaveValue("/compute/training/dataset-cache/english-v1-ui-fixture");
  await expect(page.getByRole("region", { name: "Dataset mixture", exact: true })).toContainText("45.0%");
  await expect(page.getByLabel("libri working cache", { exact: true })).toHaveValue("/compute/training/dataset-cache/libri-v1");
  await page.getByLabel("libri feature cache", { exact: true }).fill("/compute/features/libri");
  await page.getByRole("button", { name: "5 Review", exact: true }).click();
  await page.getByRole("button", { name: "Check setup", exact: true }).click();
  await expect(page.getByRole("alert")).toContainText("Set a feature cache for each source");
  if (process.env.NAIM_TRAINING_GALLERY) await page.screenshot({ path: join(process.env.NAIM_TRAINING_GALLERY, `${testInfo.project.name}-cache-paths-error-fixture.png`), fullPage: true });
  await page.getByRole("button", { name: "3 Dataset", exact: true }).click();
  await page.getByRole("button", { name: "Inspect dataset", exact: true }).click();
  expect(inspectionRequests.at(-1).training_config.dataset_sources.map((source) => source.dataset_root)).toEqual([
    "/storage/datasets/libri", "/storage/datasets/vox", "/storage/datasets/fleurs"]);
  await page.getByText("Prepare an English speech dataset", { exact: true }).click();
  await page.getByRole("combobox", { name: "Storage node", exact: true }).selectOption("storage-fixture");
  await expect(page.getByLabel("Dataset directory on storage", { exact: true })).toHaveValue(/\/storage\/training\/datasets\//);
  const gallery = process.env.NAIM_TRAINING_GALLERY;
  if (gallery) await page.screenshot({ path: join(gallery, `${testInfo.project.name}-storage-version-fixture.png`), fullPage: true });
  await page.getByRole("button", { name: "History", exact: true }).click();
  await page.getByRole("button", { name: /^English dataset · UI fixture/ }).click();
  await expect(page.getByRole("region", { name: "Prepared dataset result", exact: true })).toBeVisible();
  if (gallery) await page.screenshot({ path: join(gallery, `${testInfo.project.name}-dataset-ready-fixture.png`), fullPage: true });
  const findings = await page.evaluate(async () => (await axe.run(document.querySelector(".training-workspace"),
    { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter((item) => ["serious", "critical"].includes(item.impact)));
  expect(findings).toEqual([]);
  expect(await page.evaluate(() => document.documentElement.scrollWidth - innerWidth)).toBeLessThanOrEqual(1);
  expect(errors).toEqual([]);
});

test("a mixture uses source weights and a verified dictionary before preparation", async ({ page }, testInfo) => {
  const sources = ["alpha", "beta"].map((name) => ({ id: name, method: "dataset_prepare", status: "completed", phase: "completed",
    node_name: "storage-fixture", output_name: `${name} source · UI fixture`, result: {
      dataset_path: `/storage/datasets/${name}`, dataset_artifact: { version: `${name}-v1`, storage_node_name: "storage-fixture",
        archive_path: `/storage/datasets/${name}/package/dataset.tar`, archive_sha256: "a".repeat(64), manifest_sha256: "b".repeat(64) },
      inspection: { valid: true, word_count: name === "alpha" ? 229457 : undefined,
        splits: { train: { rows: 100, hours: 1 }, validation: { rows: 10, hours: .1 }, test: { rows: 10, hours: .1 } } } } }));
  const captured = [];
  let queued;
  const nodes = [{ node_name: "storage-fixture", storage_root: "/storage", session_state: "connected" }];
  const runFixture = trainingRunFixture();
  await page.route("**/api/v1/**", async (route) => {
    const name = new URL(route.request().url()).pathname;
    if (await runFixture(route, [...sources, ...(queued ? [queued] : [])])) return;
    const json = (value) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(value) });
    if (name.endsWith("/stream")) return route.fulfill({ status: 200, contentType: "text/event-stream", body: "" });
    if (name.endsWith("/auth/state")) return json({ authenticated: true, setup_required: false, user: { username: "operator", role: "admin" } });
    if (name.endsWith("/hostd/hosts")) return json({ hosts: nodes, items: nodes });
    if (name.endsWith("/model-library")) return json({ items: [], roots: [], nodes });
    if (name.endsWith("/training/jobs")) {
      if (route.request().method() === "POST") {
        const payload = route.request().postDataJSON(); captured.push(payload);
        queued = { ...payload, status: "queued", phase: "queued" };
        return json({ job: queued });
      }
      return json({ jobs: [...sources, ...(queued ? [queued] : [])] });
    }
    const source = sources.find((item) => name.endsWith(`/training/jobs/${item.id}`));
    if (source) return json({ job: source });
    if (name.endsWith(`/training/jobs/${queued?.id}`)) return json({ job: queued });
    if (/\/training\/jobs\/[^/]+$/.test(new URL(route.request().url()).pathname)) return route.fulfill({ status: 404, contentType: "application/json", body: '{"message":"job not found"}' });
    return json({ items: [], nodes: [], presets: [], observations: [], events: [] });
  });
  await page.addInitScript(axe.source);
  await page.goto("/?page=models");
  await page.getByRole("tab", { name: /^Training/ }).click();
  await page.getByRole("button", { name: "Job setup", exact: true }).click();
  await page.getByRole("combobox", { name: "Task", exact: true }).selectOption("hf-audio-ctc");
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByRole("button", { name: "Next", exact: true }).click();
  await page.getByRole("combobox", { name: "Dataset location", exact: true }).selectOption("storage");
  await page.getByText("Prepare a dataset mixture", { exact: true }).click();
  await page.getByRole("combobox", { name: "Mixture storage node", exact: true }).selectOption("storage-fixture");
  await page.getByRole("combobox", { name: "Add source version", exact: true }).selectOption("beta");
  await page.getByLabel("Source 1 name", { exact: true }).fill("vox");
  await page.getByLabel("Source 1 weight", { exact: true }).fill("45");
  await page.getByRole("combobox", { name: "Add source version", exact: true }).selectOption("alpha");
  await page.getByLabel("Source 2 name", { exact: true }).fill("libri");
  await page.getByLabel("Source 2 weight", { exact: true }).fill("50");
  await expect(page.getByRole("radio", { name: "Use this dictionary", exact: true })).toBeChecked();
  const hitArea = await page.getByRole("radio", { name: "Use this dictionary", exact: true }).locator("..").boundingBox();
  expect(hitArea.height).toBeGreaterThanOrEqual(44);
  await page.getByLabel("Mixture version", { exact: true }).fill("mixed-fixture-v1");
  await page.getByLabel("Mixture directory on storage", { exact: true }).fill("/storage/datasets/mixed-fixture-v1");
  const gallery = process.env.NAIM_TRAINING_GALLERY;
  if (gallery) { await mkdir(gallery, { recursive: true }); await page.screenshot({ path: join(gallery, `${testInfo.project.name}-mixture-builder-fixture.png`), fullPage: true }); }
  const findings = await page.evaluate(async () => (await axe.run(document.querySelector(".training-workspace"),
    { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } })).violations.filter((item) => ["serious", "critical"].includes(item.impact)));
  expect(findings).toEqual([]);
  expect(await page.evaluate(() => document.documentElement.scrollWidth - innerWidth)).toBeLessThanOrEqual(1);
  await page.getByRole("button", { name: "Prepare mixture on storage", exact: true }).click();
  await expect.poll(() => captured.length).toBe(1);
  expect(captured[0].training_config.gpu_ids).toEqual([]);
  expect(captured[0].training_config.dataset_recipe.sources.map(({ name, sampling_weight, vocabulary }) => ({ name, sampling_weight, vocabulary })))
    .toEqual([{ name: "vox", sampling_weight: 45, vocabulary: false }, { name: "libri", sampling_weight: 50, vocabulary: true }]);
});

test("run status checkboxes and name search combine while progress updates in the open log", async ({ page }, testInfo) => {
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
  await page.getByRole("button", { name: "Job setup", exact: true }).click();
  await page.getByRole("button", { name: "5 Review", exact: true }).click();
  await expect(page.getByLabel("Search runs", { exact: true })).not.toBeVisible();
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
  delete jobs[1].assignment_progress;
  await expect(activity).toContainText("en/train-00001.parquet");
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

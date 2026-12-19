import axe from "axe-core";
import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";
import { stopMotion } from "./stopMotion.js";

// Screens of the control board for the design review, when SHIELD_REVIEW_DIR is set.
const reviewDir = process.env.SHIELD_REVIEW_DIR || "";

const planes = [
  { name: "lt-demoapp", state: "running", plane_mode: "llm", generation: 7, applied_generation: 7, instance_count: 3 },
  { name: "maglev-service", state: "running", plane_mode: "llm", generation: 12, applied_generation: 11, staged_update: true, instance_count: 2 },
  { name: "sampleapp-train", state: "running", plane_mode: "compute", failed_assignments: 1, generation: 4, applied_generation: 4 },
  { name: "lx-polygraph", state: "stopped", plane_mode: "llm", generation: 2, applied_generation: 2 },
];

function host(name, { vram, memory, plane, status = "ready", runtime = true, gpuTemp = 0 }) {
  return {
    node_name: name,
    status,
    heartbeat_at: "2026-12-05 07:20:00",
    runtime_status: { available: runtime },
    observed_state: { instances: plane.map((planeName) => ({ plane_name: planeName })) },
    cpu_telemetry: {
      summary: {
        loadavg_1m: 3.2,
        total_memory_bytes: 128_000_000_000,
        used_memory_bytes: 128_000_000_000 * memory,
        temperature_available: true,
        max_temperature_c: 61,
      },
    },
    gpu_telemetry: {
      summary: vram
        ? { device_count: 1, total_vram_mb: 96_000, used_vram_mb: 96_000 * vram, temperature_device_count: 1, hottest_temperature_c: gpuTemp }
        : { device_count: 0 },
    },
    network_telemetry: { summary: { tx_bytes: 9_000_000_000 } },
    disk_telemetry: { summary: { write_bytes: 4_000_000_000 } },
  };
}

const observations = [
  host("buildhost", { vram: 0.52, memory: 0.4, plane: ["lt-demoapp", "sampleapp-train"], gpuTemp: 71 }),
  host("gpu01", { vram: 0.94, memory: 0.7, plane: ["lt-demoapp", "maglev-service"], gpuTemp: 86 }),
  host("main", { memory: 0.3, plane: [], status: "stale", runtime: false }),
];

const events = [
  { id: 3, created_at: "2026-12-05 07:19:40", category: "host-assignment", event_type: "failed", severity: "error", plane_name: "sampleapp-train", node_name: "buildhost", message: "Assignment failed: no free GPU memory" },
  { id: 2, created_at: "2026-12-05 07:12:03", category: "plane", event_type: "update-staged", severity: "warning", plane_name: "maglev-service", message: "Generation 12 is staged" },
  { id: 1, created_at: "2026-12-05 07:02:10", category: "plane", event_type: "started", severity: "info", node_name: "gpu01", message: "Plane started" },
];

async function installBoardFixtures(page) {
  await installApiFixtures(page);
  await page.route("**/api/v1/**", async (route) => {
    const url = new URL(route.request().url());
    const json = (payload) =>
      route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (url.pathname === "/api/v1/planes") return json({ items: planes });
    if (url.pathname === "/api/v1/host-observations") return json({ observations });
    if (url.pathname === "/api/v1/events") return json({ events });
    return route.fallback();
  });
}

async function axeViolations(page) {
  await stopMotion(page);
  const results = await page.evaluate(async (source) => {
    // eslint-disable-next-line no-eval
    window.eval(source);
    return window.axe.run(document, { runOnly: ["wcag2a", "wcag2aa"] });
  }, axe.source);
  return results.violations.map((item) => `${item.id}: ${item.nodes.map((node) => node.target).join(" ")}`);
}

test("Overview shows the fleet as a control board", async ({ page }, testInfo) => {
  await installBoardFixtures(page);
  await page.goto("/");
  await expect(page.getByRole("heading", { name: "Fleet overview" })).toBeVisible();

  const annunciator = page.getByRole("list", { name: "Alarm annunciator" });
  await expect(annunciator.getByRole("link", { name: /Plane fault: alarm, sampleapp-train/ })).toBeVisible();
  await expect(annunciator.getByRole("link", { name: /Node down: alarm, main/ })).toBeVisible();
  await expect(annunciator.getByRole("link", { name: /Memory full: alarm, gpu01 94%/ })).toBeVisible();
  // The controller gives the levels.
  await expect(annunciator.getByRole("link", { name: /GPU hot: alarm, 86 °C/ })).toBeVisible();
  await expect(page.getByText("Red zone: memory from 90%, temperature from 85 °C; temperature scale 0–100 °C")).toBeVisible();
  await expect(annunciator.getByRole("link", { name: /Update staged: alarm, maglev-service/ })).toBeVisible();

  const mimic = page.getByRole("group", { name: /Mimic diagram/ });
  await expect(mimic.getByRole("link", { name: /Plane lt-demoapp: RUN, llm, nodes gpu01, buildhost/ })).toBeVisible();
  await expect(mimic.getByRole("link", { name: /Plane lx-polygraph: OFF/ })).toBeVisible();
  await expect(mimic.locator(".mimic-feeder.is-live")).toHaveCount(1);

  await expect(page.getByRole("button", { name: "gpu01: 94%. Open chart" })).toBeVisible();
  await expect(page.locator(".logbook-lines li")).toHaveCount(3);
  expect(await axeViolations(page)).toEqual([]);

  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/overview-${testInfo.project.name}.png`, fullPage: true });
  }

  await mimic.getByRole("link", { name: /Plane sampleapp-train/ }).click();
  await expect(page).toHaveURL(/\/planes\/sampleapp-train/);
});

test("Overview board has no red alarms on an empty fleet", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  await page.goto("/");
  await expect(page.getByRole("heading", { name: "Fleet overview" })).toBeVisible();
  await expect(page.locator(".annunciator-window.is-red")).toHaveCount(0);
  await expect(page.getByText("No entries. Routine host reports are not written here.")).toBeVisible();
  expect(await axeViolations(page)).toEqual([]);
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/overview-empty-${testInfo.project.name}.png`, fullPage: true });
  }
});

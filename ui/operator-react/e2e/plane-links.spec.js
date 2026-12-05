import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";

// Screens for the design review, when PLANE_LINKS_REVIEW_DIR is set.
const reviewDir = process.env.PLANE_LINKS_REVIEW_DIR || "";

const gpuShortage =
  "not enough GPU memory for the model on node node-b: GPU 3 needs 22135 MiB, the plane share is 20000 MiB, short 2135 MiB";

const hosts = [
  { node_name: "node-a", session_state: "connected", advertised_address: "http://10.102.0.1:29999", link_address: "10.102.0.1" },
  { node_name: "node-b", session_state: "connected", advertised_address: null, link_address: null },
  { node_name: "node-c", session_state: "connected", advertised_address: null, link_address: "10.102.0.3" },
];

const desiredState = {
  plane_name: "alpha",
  plane_mode: "llm",
  instances: [
    {
      name: "infer-alpha",
      role: "infer",
      node_name: "node-a",
      environment: {
        NAIM_REPLICA_UPSTREAMS:
          "http://infer-alpha-replica-0:8000,http://infer-alpha-replica-1:8000,http://infer-alpha-replica-2:8000",
      },
    },
    { name: "infer-alpha-replica-0", role: "infer", node_name: "node-a", gpu_device: "0", environment: {} },
    { name: "infer-alpha-replica-1", role: "infer", node_name: "node-b", gpu_device: "3", environment: {} },
    { name: "infer-alpha-replica-2", role: "infer", node_name: "node-c", gpu_device: "1", environment: {} },
  ],
};

async function mockPlane(page) {
  await installApiFixtures(page);
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) =>
      route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") {
      return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm", generation: 4, applied_generation: 4 }] });
    }
    if (path === "/api/v1/planes/alpha") {
      return json({
        name: "alpha",
        plane_name: "alpha",
        state: "running",
        desired_state: desiredState,
        desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm" },
      });
    }
    if (path === "/api/v1/planes/alpha/interaction/status") {
      return json({
        plane_name: "alpha",
        plane_state: "running",
        ready: false,
        reason: "gpu_memory_insufficient",
        failure_detail: gpuShortage,
      });
    }
    if (path === "/api/v1/hostd/hosts") return json({ items: hosts });
    return route.fallback();
  });
}

test("the plane shows its links to replicas on other nodes", async ({ page }, testInfo) => {
  await mockPlane(page);
  await page.goto("/planes/alpha");
  const links = page.locator("section.subpanel").filter({ has: page.getByRole("heading", { name: "Plane links" }) });
  await expect(links).toBeVisible();
  await expect(links.locator("article")).toHaveCount(2);
  const missing = links.locator("article").filter({ hasText: "infer-alpha-replica-1" });
  await expect(missing).toContainText("node-b");
  await expect(missing.locator(".metric-row").filter({ hasText: "Link address" })).toContainText("missing");
  await expect(missing.locator(".field-hint")).toContainText("Set NAIM_HOSTD_LINK_ADDRESS on node-b");
  const ready = links.locator("article").filter({ hasText: "infer-alpha-replica-2" });
  await expect(ready).toContainText("10.102.0.3");
  await expect(links).not.toContainText("infer-alpha-replica-0");
  if (reviewDir) {
    await links.scrollIntoViewIfNeeded();
    await links.screenshot({ path: `${reviewDir}/plane-links-${testInfo.project.name}.png` });
  }
});

test("the interaction panel names the GPU and the missing memory", async ({ page }, testInfo) => {
  await mockPlane(page);
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Interaction/ }).click();
  const panel = page.locator("section.interaction-panel");
  await expect(panel.getByText("Interaction unavailable")).toBeVisible();
  await expect(panel.getByText(gpuShortage)).toBeVisible();
  if (reviewDir) {
    await panel.screenshot({ path: `${reviewDir}/gpu-shortage-${testInfo.project.name}.png` });
  }
});

test("the node overview shows the link address", async ({ page }, testInfo) => {
  await mockPlane(page);
  await page.goto("/nodes");
  await page.getByRole("button", { name: "open node overview for node-a" }).click();
  const overview = page.getByRole("dialog", { name: "node overview node-a" });
  const row = overview.locator(".metric-row").filter({ hasText: "Link address" });
  await expect(row).toContainText("10.102.0.1");
  if (reviewDir) {
    await row.scrollIntoViewIfNeeded();
    await page.screenshot({ path: `${reviewDir}/node-link-address-${testInfo.project.name}.png` });
  }
});

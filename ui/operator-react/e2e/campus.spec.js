import axe from "axe-core";
import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";
import { buildCampus } from "./campusFixture.js";

// Screens of the campus for the design review, when CAMPUS_REVIEW_DIR is set.
const reviewDir = process.env.CAMPUS_REVIEW_DIR || "";
const campus = buildCampus();

async function shot(page, testInfo, name, part = ".campus-page") {
  if (!reviewDir) return;
  if (!testInfo.project.name.startsWith("desktop-")) {
    await page.locator(part).first().evaluate((element) => element.scrollIntoView({ block: "start" }));
    // Let the browser paint the new scroll position before the screenshot.
    await page.evaluate(() => new Promise((resolve) => requestAnimationFrame(() => requestAnimationFrame(resolve))));
  }
  await page.screenshot({ path: `${reviewDir}/${name}-${testInfo.project.name}.png` });
}

async function setReviewViewport(page, testInfo) {
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
}

async function installCampus(page, requests, answer = () => campus) {
  await installApiFixtures(page);
  await page.route("**/api/v1/campus**", (route) => {
    const url = new URL(route.request().url());
    requests.push(url.search);
    return route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(answer(url, requests.length)) });
  });
}

test("the campus shows a full site, its districts, plants and planes", async ({ page }, testInfo) => {
  const requests = [];
  const goals = [];
  await setReviewViewport(page, testInfo);
  await installCampus(page, requests);
  await page.route("**/api/v1/planes/*/office/goals", (route) => {
    goals.push([new URL(route.request().url()).pathname, route.request().postDataJSON()]);
    return route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify({ id: "goal-1" }) });
  });

  await page.goto("/campus");
  await expect(page.getByRole("heading", { name: /^Site · 2081 planes/ })).toBeVisible();
  await expect(page.getByRole("status").filter({ hasText: "2081 of 2081 planes" })).toBeVisible();
  // Only the visible rows are in the page.
  const rows = page.locator(".campus-rows li");
  expect(await rows.count()).toBeLessThan(60);
  await expect(rows.first()).toContainText("tenant-nordbank");
  await expect(rows.first()).toContainText("Alarm");
  const annunciator = page.getByRole("list", { name: "Annunciator" });
  await expect(annunciator.locator(".annunciator-window.is-red")).toHaveCount(2);
  await expect(page.getByRole("button", { name: /Needs me/ }).first()).toContainText(String(campus.totals.needs));
  await shot(page, testInfo, "campus-site");

  // The end of the long list: the stopped planes come last.
  await page.locator(".campus-rows").evaluate((element) => { element.scrollTop = element.scrollHeight; });
  await expect(rows.last()).toContainText("Stopped");

  // A lamp sets the filter.
  await annunciator.getByRole("button", { name: /Needs me/ }).click();
  await expect(page.getByLabel("Filter planes")).toHaveValue("needs");
  const needPlanes = campus.planes.filter((plane) => plane.needs > 0).length;
  await expect(page.getByRole("status").filter({ hasText: `${needPlanes} of 2081 planes` })).toBeVisible();
  await expect(page).toHaveURL(/q=needs/);
  await shot(page, testInfo, "campus-filter-needs", ".campus-plain");

  // A district.
  await page.getByRole("link", { name: /^DemoApp AI/ }).first().click();
  await expect(page).toHaveURL(/\/campus\/districts\/DemoApp%20AI/);
  await expect(page.getByRole("heading", { name: /^District DemoApp AI/ })).toBeVisible();
  await expect(page.getByRole("navigation", { name: "Breadcrumbs" })).toContainText("DemoApp AI");
  await page.getByLabel("Filter planes").fill("");
  await expect(page.getByRole("status").filter({ hasText: "253 of 253 planes" })).toBeVisible();
  await expect(page.getByRole("list", { name: "Servers" }).locator(".is-hot")).toHaveCount(6);
  await shot(page, testInfo, "campus-district");

  // A plane and the order desk.
  await page.getByLabel("Filter planes").fill("demoapp-ai-chat-1");
  await rows.locator(".campus-cell-plane", { hasText: /^demoapp-ai-chat-1$/ }).click();
  const inspector = page.locator(".campus-inspector");
  await expect(inspector.getByRole("heading", { name: "demoapp-ai-chat-1" })).toBeVisible();
  await expect(inspector.getByRole("list", { name: "Causes" })).toContainText("hot_node");
  await expect(inspector.getByRole("link", { name: "Open office" })).toHaveAttribute("href", /\/planes\/demoapp-ai-chat-1\?tab=office$/);
  await page.getByLabel("Goal text").fill("Find the cause of the slow answers.");
  await page.getByRole("button", { name: "Give goal" }).click();
  await expect(page.getByRole("status").filter({ hasText: "The goal went to the office of demoapp-ai-chat-1." })).toBeVisible();
  expect(goals).toEqual([["/api/v1/planes/demoapp-ai-chat-1/office/goals", { text: "Find the cause of the slow answers.", origin: "operator" }]]);
  await shot(page, testInfo, "campus-plane", ".campus-inspector");

  // A plant.
  await page.locator(".campus-rail").getByRole("button", { name: /^P-14/ }).click();
  await expect(inspector.getByRole("heading", { name: "P-14" })).toBeVisible();
  await expect(inspector.getByRole("table")).toContainText("hot");
  await shot(page, testInfo, "campus-plant", ".campus-inspector");

  // The inbox.
  await page.locator(".campus-bar").getByRole("button", { name: /Needs me/ }).click();
  await expect(page.getByRole("heading", { name: /^Needs me · / })).toBeVisible();
  await expect(page.locator(".campus-inbox-group")).toHaveCount(1);
  await page.getByRole("link", { name: "All districts" }).click();
  await page.locator(".campus-bar").getByRole("button", { name: /Needs me/ }).click();
  await expect(page.locator(".campus-inbox-group")).toHaveCount(12);
  await shot(page, testInfo, "campus-inbox", ".campus-inspector");

  // Later requests ask only for the changes.
  expect(requests[0]).toBe("");
  await expect.poll(() => requests.some((search) => search.includes("epoch=fixture-epoch") && search.includes("since=1"))).toBe(true);
});

test("the campus applies a delta of the API", async ({ page }) => {
  const requests = [];
  const changed = { ...campus.planes.find((plane) => plane.name === "sampleapp-chat-1"), status: "alarm", reasons: ["apply_failed:p-01-n01"] };
  await installCampus(page, requests, (url) =>
    url.searchParams.get("since")
      ? { ...campus, revision: 2, full: false, districts: [], plants: [], planes: [changed], removed: { districts: [], plants: [], planes: ["sandbox-chat-121"] } }
      : campus);
  await page.goto("/campus?q=sampleapp-chat-1");
  await expect(page.locator(".campus-rows li").first()).toContainText("OK");
  // The next poll (every 5 seconds) gets the delta.
  await expect(page.locator(".campus-rows li").first()).toContainText("Alarm", { timeout: 12000 });
  await page.getByLabel("Filter planes").fill("sandbox-chat-121");
  await expect(page.getByText("No planes match the filter.")).toBeVisible();
});

async function seriousViolations(page) {
  return page.evaluate(async () => {
    const result = await window.axe.run(document, { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } });
    return result.violations
      .filter(({ impact }) => impact === "serious" || impact === "critical")
      .map(({ id, nodes }) => ({ id, targets: nodes.slice(0, 5).map(({ target }) => target.join(" ")) }));
  });
}

test("the campus with live data has no serious WCAG A/AA violations", async ({ page }) => {
  await installCampus(page, []);
  await page.addInitScript(axe.source);
  await page.goto("/campus");
  await expect(page.getByRole("status").filter({ hasText: "2081 of 2081 planes" })).toBeVisible();
  expect(await seriousViolations(page)).toEqual([]);
  await page.goto("/campus/districts/DemoApp%20AI?select=plane%3Ademoapp-ai-chat-1");
  await expect(page.locator(".campus-inspector").getByRole("heading", { name: "demoapp-ai-chat-1" })).toBeVisible();
  expect(await seriousViolations(page)).toEqual([]);
  await page.goto("/campus?select=plant%3AP-14");
  await expect(page.locator(".campus-inspector").getByRole("heading", { name: "P-14" })).toBeVisible();
  expect(await seriousViolations(page)).toEqual([]);
  await page.goto("/campus?panel=inbox");
  await expect(page.getByRole("heading", { name: /^Needs me · / })).toBeVisible();
  expect(await seriousViolations(page)).toEqual([]);
});

test("the campus shows an error when the API fails", async ({ page }, testInfo) => {
  await setReviewViewport(page, testInfo);
  await installApiFixtures(page);
  await page.route("**/api/v1/campus**", (route) =>
    route.fulfill({ status: 500, contentType: "application/json", body: JSON.stringify({ status: "internal_error", message: "database is locked" }) }));
  await page.goto("/campus");
  await expect(page.getByRole("alert")).toContainText("database is locked");
  await shot(page, testInfo, "campus-error");
});

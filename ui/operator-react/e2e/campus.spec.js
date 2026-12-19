import axe from "axe-core";
import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";
import { buildCampus, buildInbox } from "./campusFixture.js";
import { stopMotion } from "./stopMotion.js";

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
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (url.pathname === "/api/v1/campus/inbox") return json(buildInbox(campus, url.searchParams.get("district") || ""));
    if (url.pathname === "/api/v1/campus/rollouts") return json({ rollouts: [] });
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

  await page.goto("/campus?view=plain");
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
  await page.goto("/campus?view=plain&q=sampleapp-chat-1");
  await expect(page.locator(".campus-rows li").first()).toContainText("OK");
  // The next poll (every 5 seconds) gets the delta.
  await expect(page.locator(".campus-rows li").first()).toContainText("Alarm", { timeout: 12000 });
  await page.getByLabel("Filter planes").fill("sandbox-chat-121");
  await expect(page.getByText("No planes match the filter.")).toBeVisible();
});

test("the avenues show each district as a street and each plane as a building", async ({ page }, testInfo) => {
  test.skip(testInfo.project.name.startsWith("phone-"), "a phone shows district cards");
  await setReviewViewport(page, testInfo);
  await installCampus(page, []);
  await page.goto("/campus");
  const avenues = page.getByRole("list", { name: "Avenues" });
  await expect(avenues.locator(".campus-avenue")).toHaveCount(12);
  await expect(page.locator(".campus-city .campus-building")).toHaveCount(2081);
  // In front of each skyline: the houses of four planes, trees, lamps and people on the sidewalk.
  await expect(page.locator(".campus-city .campus-house")).toHaveCount(12 * 4);
  await expect(page.locator(".campus-city .campus-walker").first()).toBeAttached();
  // Stable order: the districts and the buildings keep their places.
  await expect(avenues.locator(".campus-avenue").first()).toContainText("CASI");
  await expect(avenues.locator(".campus-avenue").last()).toContainText("tenant-nordbank");
  await shot(page, testInfo, "campus-avenues", ".campus-city");

  // A building opens its plane in the inspector.
  const building = page.locator('.campus-city .campus-building[data-plane="tenant-nordbank-support-8"]');
  await building.dispatchEvent("click");
  await expect(page).toHaveURL(/select=plane%3Atenant-nordbank-support-8/);
  const inspector = page.locator(".campus-inspector");
  await expect(inspector.getByRole("heading", { name: "tenant-nordbank-support-8" })).toBeVisible();
  await expect(building).toHaveClass(/is-selected/);

  // The hover card names the building under the pointer.
  if (testInfo.project.name.startsWith("desktop-")) {
    const box = await page.locator('.campus-city [data-plane="sampleapp-chat-1"] .campus-hit').boundingBox();
    // The top of the skyline: the houses stand in front of its lower part.
    await page.mouse.move(box.x + box.width / 2, box.y + 2);
    await expect(page.locator(".campus-hover-card")).toContainText("sampleapp-chat-1");
    await page.mouse.move(0, 0);
    await expect(page.locator(".campus-hover-card")).toHaveCount(0);
  }

  // A lamp filter dims the other buildings.
  await page.getByRole("list", { name: "Annunciator" }).getByRole("button", { name: /Needs me/ }).click();
  const needPlanes = campus.planes.filter((plane) => plane.needs > 0).length;
  await expect(page.getByRole("status").filter({ hasText: `Filter needs · ${needPlanes} of 2081 planes` })).toBeVisible();
  await expect(page.locator(".campus-building.is-dim")).toHaveCount(2081 - needPlanes);
  await shot(page, testInfo, "campus-avenues-filter", ".campus-city");
  await page.getByRole("button", { name: "Clear" }).click();
  await expect(page.locator(".campus-building.is-dim")).toHaveCount(0);

  // "Needs first" puts the worst district first; the URL keeps the order.
  await page.getByRole("button", { name: "Needs first" }).click();
  await expect(page).toHaveURL(/street=needs/);
  await expect(avenues.locator(".campus-avenue").first()).toContainText("tenant-nordbank");
  await shot(page, testInfo, "campus-avenues-needs", ".campus-city");

  // The plate of a district opens its street and keeps the order.
  await page.getByRole("link", { name: /^District DemoApp AI:/ }).click();
  await expect(page).toHaveURL(/\/campus\/districts\/DemoApp%20AI\?.*street=needs/);
  await expect(page.getByRole("heading", { name: "Street of DemoApp AI" })).toBeVisible();
  const towers = page.locator(".campus-tower");
  await expect(towers).toHaveCount(10);
  await expect(page.locator(".campus-plant")).toHaveCount(3);
  // A plant hall has racks with one unit and one LED for each server, and an engineer.
  await expect(page.locator(".campus-plant").first().locator(".campus-server-led")).not.toHaveCount(0);
  await expect(page.locator(".campus-plant .art-person")).toHaveCount(3);
  await expect(page.locator(".campus-city [data-plane]")).toHaveCount(253 + 10);
  await expect(page.getByText(/Power P-14 P-0\d P-0\d \+1/)).toBeVisible();
  await shot(page, testInfo, "campus-street", ".campus-city");
  if (reviewDir && testInfo.project.name.startsWith("desktop-")) {
    // A tall window shows the whole street above the goal bar.
    await page.setViewportSize({ width: 1440, height: 1500 });
    await page.locator(".campus-street-frame").screenshot({ path: `${reviewDir}/campus-street-art-${testInfo.project.name}.png` });
    await page.setViewportSize({ width: 1440, height: 900 });
  }

  // A tower is a button: the keyboard selects it.
  const first = towers.first();
  const name = await first.getAttribute("data-plane");
  await first.focus();
  await page.keyboard.press("Enter");
  await expect(inspector.getByRole("heading", { name })).toBeVisible();
  await expect(first).toHaveAttribute("aria-pressed", "true");
  await shot(page, testInfo, "campus-street-plane");

  // A plant hall opens the plant; the hot plant comes first.
  await page.getByRole("button", { name: /^Power plant P-14:/ }).click();
  await expect(inspector.getByRole("heading", { name: "P-14" })).toBeVisible();
  await expect(page.locator(".campus-plant .campus-server.is-hot")).toHaveCount(6);
  await shot(page, testInfo, "campus-street-plant");

  // Plain view keeps the district and shows the rail.
  await page.getByRole("button", { name: "Plain view" }).click();
  await expect(page).toHaveURL(/view=plain/);
  await expect(page.getByRole("status").filter({ hasText: "253 of 253 planes" })).toBeVisible();
  await expect(page.locator(".campus-rail")).toBeVisible();
});

test("a phone shows the districts as cards and a district as a list", async ({ page }, testInfo) => {
  test.skip(!testInfo.project.name.startsWith("phone-"), "only a phone has the cards");
  await installCampus(page, []);
  await page.goto("/campus");
  const cards = page.getByRole("list", { name: "Districts" });
  await expect(cards.getByRole("link")).toHaveCount(12);
  await expect(page.locator(".campus-rail")).toHaveCount(0);
  await shot(page, testInfo, "campus-avenues", ".campus-city");
  await cards.getByRole("link", { name: /^District DemoApp AI:/ }).click();
  await expect(page).toHaveURL(/\/campus\/districts\/DemoApp%20AI/);
  await expect(page.getByText("On a small screen a district is a list.")).toBeVisible();
  await expect(page.getByRole("status").filter({ hasText: "253 of 253 planes" })).toBeVisible();
  await shot(page, testInfo, "campus-street", ".campus-scene");
});

async function seriousViolations(page) {
  await stopMotion(page);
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
  await page.goto("/campus?view=plain");
  await expect(page.getByRole("status").filter({ hasText: "2081 of 2081 planes" })).toBeVisible();
  expect(await seriousViolations(page)).toEqual([]);
  await page.goto("/campus");
  await expect(page.locator(".campus-city [data-plane]").first()).toBeAttached();
  expect(await seriousViolations(page)).toEqual([]);
  await page.goto("/campus?q=needs");
  await expect(page.locator(".campus-filter-chip, .campus-avenue-cards").first()).toBeVisible();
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

// WCAG contrast of two colours in the form "rgb(1, 2, 3)".
function contrast(...colors) {
  const [dark, light] = colors.map((color) => {
    const [red, green, blue] = color.match(/[\d.]+/g).map((value) => {
      const part = Number(value) / 255;
      return part <= 0.04045 ? part / 12.92 : ((part + 0.055) / 1.055) ** 2.4;
    });
    return 0.2126 * red + 0.7152 * green + 0.0722 * blue;
  }).sort((left, right) => left - right);
  return (light + 0.05) / (dark + 0.05);
}

test("a red lamp has enough contrast in each phase of its blink", async ({ page }) => {
  await installCampus(page, []);
  await page.goto("/campus?view=plain");
  const lamp = page.locator(".annunciator-window.is-red").first();
  await expect(lamp).toBeVisible();
  const phases = await lamp.evaluate((element) => {
    const blink = element.getAnimations().find(({ animationName }) => animationName === "annunciator-blink");
    blink.pause();
    const { duration } = blink.effect.getComputedTiming();
    return [0, 0.25, 0.5, 0.75, 0.99].map((part) => {
      blink.currentTime = part * duration;
      const { color, backgroundColor } = getComputedStyle(element);
      return { part, color, backgroundColor };
    });
  });
  // The lamp is bright, dark, or between the two.
  expect(new Set(phases.map(({ backgroundColor }) => backgroundColor)).size).toBe(3);
  for (const { part, color, backgroundColor } of phases) {
    expect(contrast(color, backgroundColor), `${color} on ${backgroundColor} at ${part}`).toBeGreaterThanOrEqual(4.5);
  }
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

import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";
import { buildCampus, buildInbox } from "./campusFixture.js";

// Screens of the UI scale for the design review, when SCALE_REVIEW_DIR is set.
const reviewDir = process.env.SCALE_REVIEW_DIR || "";

// The UI is drawn for 1920 × 1080; a larger screen shows it magnified.
const SCREENS = [
  { width: 1920, height: 1080, zoom: 1 },
  { width: 2560, height: 1440, zoom: 1.33 },
  { width: 3840, height: 2160, zoom: 2 },
];

// One district with six planes: the page is shorter than the screen.
function smallCampus() {
  const full = buildCampus();
  const planes = full.planes.filter((plane) => plane.district === "Maglev" && plane.status === "ok").slice(0, 6);
  const plantNames = new Set(planes.flatMap((plane) => plane.plants));
  const district = { ...full.districts.find((item) => item.name === "Maglev"), planes: planes.length };
  return {
    ...full,
    totals: { ...full.totals, planes: planes.length, districts: 1, plants: plantNames.size },
    districts: [district],
    plants: full.plants.filter((plant) => plantNames.has(plant.name)),
    planes,
  };
}

async function installCampus(page, campus) {
  await installApiFixtures(page);
  await page.route("**/api/v1/campus**", (route) => {
    const url = new URL(route.request().url());
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (url.pathname === "/api/v1/campus/inbox") return json(buildInbox(campus, url.searchParams.get("district") || ""));
    if (url.pathname === "/api/v1/campus/rollouts") return json({ rollouts: [] });
    return json(campus);
  });
}

// Boxes in screen pixels: under zoom, getBoundingClientRect, innerHeight and
// the clientWidth of the root are in screen pixels.
async function layout(page) {
  return page.evaluate(() => {
    const root = document.documentElement;
    const zoom = Number(getComputedStyle(root).zoom) || 1;
    const shell = document.querySelector(".app-shell").getBoundingClientRect();
    const content = document.querySelector(".page-column > :last-child").getBoundingClientRect();
    return {
      zoom,
      screenWidth: root.clientWidth,
      screenHeight: innerHeight,
      shell: { left: shell.left, right: shell.right, top: shell.top, bottom: shell.bottom },
      contentBottom: content.bottom,
      overflowX: root.scrollWidth - root.clientWidth,
    };
  });
}

function expectFullScreen(box, zoom) {
  expect(box.zoom).toBeCloseTo(zoom, 2);
  // The board covers the window: no field at the sides, above or under it.
  expect(box.shell.left).toBeLessThanOrEqual(1);
  expect(box.shell.right).toBeGreaterThanOrEqual(box.screenWidth - 2);
  expect(box.shell.top).toBeLessThanOrEqual(1);
  expect(box.shell.bottom).toBeGreaterThanOrEqual(box.screenHeight - 1);
  // The page reaches the bottom padding of the board.
  expect(box.contentBottom).toBeGreaterThanOrEqual(box.shell.bottom - 24 * zoom - 2);
  expect(box.overflowX).toBeLessThanOrEqual(1);
}

async function shot(page, testInfo, name, screen) {
  if (!reviewDir || testInfo.project.name !== "desktop-chromium") return;
  await page.screenshot({ path: `${reviewDir}/${name}-${screen.width}x${screen.height}.png` });
}

test.describe("the UI scale of a large screen", () => {
  test.beforeEach(({}, testInfo) => {
    test.skip(!testInfo.project.name.startsWith("desktop-"), "a large screen is a desktop");
  });

  for (const screen of SCREENS) {
    test(`the overview fills a ${screen.width} × ${screen.height} screen`, async ({ page }, testInfo) => {
      await page.setViewportSize({ width: screen.width, height: screen.height });
      await installApiFixtures(page);
      await page.goto("/");
      await expect(page.getByRole("heading", { name: "Fleet overview" })).toBeVisible();
      expectFullScreen(await layout(page), screen.zoom);
      await shot(page, testInfo, "overview", screen);
    });

    test(`a small campus fills a ${screen.width} × ${screen.height} screen`, async ({ page }, testInfo) => {
      await page.setViewportSize({ width: screen.width, height: screen.height });
      await installCampus(page, smallCampus());
      await page.goto("/campus");
      await expect(page.getByRole("list", { name: "Avenues" }).locator(".campus-avenue")).toHaveCount(1);
      const box = await layout(page);
      expectFullScreen(box, screen.zoom);
      // The city and the inspector reach the order desk.
      const parts = await page.evaluate(() => {
        const bottom = (selector) => document.querySelector(selector).getBoundingClientRect().bottom;
        return { city: bottom(".campus-city"), inspector: bottom(".campus-inspector"), desk: document.querySelector(".campus-order-desk").getBoundingClientRect().top };
      });
      expect(parts.desk - parts.city).toBeLessThanOrEqual(13 * screen.zoom + 1);
      expect(Math.abs(parts.city - parts.inspector)).toBeLessThanOrEqual(1);
      await shot(page, testInfo, "campus-small", screen);
    });

    test(`the full campus keeps its scale on a ${screen.width} × ${screen.height} screen`, async ({ page }, testInfo) => {
      await page.setViewportSize({ width: screen.width, height: screen.height });
      await installCampus(page, buildCampus());
      await page.goto("/campus");
      await expect(page.getByRole("list", { name: "Avenues" }).locator(".campus-avenue")).toHaveCount(12);
      const box = await layout(page);
      expect(box.zoom).toBeCloseTo(screen.zoom, 2);
      expect(box.shell.left).toBeLessThanOrEqual(1);
      expect(box.shell.right).toBeGreaterThanOrEqual(box.screenWidth - 2);
      await shot(page, testInfo, "campus-full", screen);

      // The hover card stands next to the pointer at each zoom.
      const hit = await page.locator('.campus-city [data-plane="sampleapp-chat-1"] .campus-hit').boundingBox();
      const x = hit.x + hit.width / 2;
      const y = hit.y + 2;
      await page.mouse.move(x, y);
      const card = await page.locator(".campus-hover-card").boundingBox();
      expect(Math.abs(card.x - (x + 14 * screen.zoom))).toBeLessThanOrEqual(3);
      expect(Math.abs(card.y - (y + 16 * screen.zoom))).toBeLessThanOrEqual(3);
    });
  }

  test("a screen of 1440 × 900 keeps zoom 1 and fills the window", async ({ page }) => {
    await page.setViewportSize({ width: 1440, height: 900 });
    await installApiFixtures(page);
    await page.goto("/");
    await expect(page.getByRole("heading", { name: "Fleet overview" })).toBeVisible();
    expectFullScreen(await layout(page), 1);
  });

  test("the zoom follows a change of the window size", async ({ page }) => {
    await page.setViewportSize({ width: 1920, height: 1080 });
    await installApiFixtures(page);
    await page.goto("/");
    await expect(page.getByRole("heading", { name: "Fleet overview" })).toBeVisible();
    expect((await layout(page)).zoom).toBe(1);
    await page.setViewportSize({ width: 3840, height: 2160 });
    await expect.poll(async () => (await layout(page)).zoom).toBe(2);
    expectFullScreen(await layout(page), 2);
  });
});

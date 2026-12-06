import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";

// Screens for the design review, when SESSION_REVIEW_DIR is set.
const reviewDir = process.env.SESSION_REVIEW_DIR || "";

async function capture(page, testInfo, name) {
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/${name}-${testInfo.project.name}.png`, fullPage: false });
  }
}

// A signed-in plane page. When `session.expired` is true, the controller
// answers as after the end of the session: the auth state is signed out, and
// each other route gets 401.
async function mockPlane(page, session) {
  await installApiFixtures(page);
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload, status = 200) =>
      route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
    if (session.expired) {
      if (path.endsWith("/auth/state")) return json({ authenticated: false, setup_required: false });
      return json({ status: "unauthorized", error: { code: "unauthorized", message: "plane API requires a browser session" } }, 401);
    }
    if (path === "/api/v1/planes") {
      return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm", generation: 3, applied_generation: 3 }] });
    }
    if (path === "/api/v1/planes/alpha") {
      return json({
        name: "alpha",
        plane_name: "alpha",
        state: "running",
        desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm" },
      });
    }
    return route.fallback();
  });
}

test("the end of the session shows the sign-in page at once", async ({ page }, testInfo) => {
  const session = { expired: false };
  await mockPlane(page, session);
  await page.goto("/planes/alpha");
  await expect(page.getByText("Plane detail")).toBeVisible();
  await capture(page, testInfo, "session-signed-in");

  const pageErrors = [];
  page.on("pageerror", (error) => pageErrors.push(error.message));
  session.expired = true;
  // The next refresh of the page gets 401.
  await expect(page.getByRole("heading", { name: "Sign in with a passkey" })).toBeVisible({ timeout: 15_000 });
  await expect(page.getByText("Plane detail")).toHaveCount(0);
  await expect(page.getByText("compute", { exact: true })).toHaveCount(0);
  // The URL stays, so the user comes back to the same page after sign-in.
  expect(new URL(page.url()).pathname).toBe("/planes/alpha");
  // The sign-out must not stop on an error (a removed state setter did so).
  expect(pageErrors).toEqual([]);
  await capture(page, testInfo, "session-expired");
});

test("a failed sign-in keeps its message", async ({ page }, testInfo) => {
  await page.route("**/api/v1/auth/state", (route) =>
    route.fulfill({ contentType: "application/json", body: JSON.stringify({ authenticated: false, setup_required: false }) }),
  );
  await page.route("**/api/v1/auth/login/begin", (route) =>
    route.fulfill({
      status: 401,
      contentType: "application/json",
      body: JSON.stringify({ status: "unauthorized", message: "unknown user or passkey" }),
    }),
  );
  await page.goto("/");
  await page.getByLabel("Username", { exact: true }).fill("nobody");
  await page.getByRole("button", { name: /continue/i }).click();
  await expect(page.getByRole("alert")).toContainText("unknown user or passkey");
  await expect(page.getByRole("heading", { name: "Sign in with a passkey" })).toBeVisible();
  await capture(page, testInfo, "session-failed-sign-in");
});

import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";

const OWNER = { id: 1, username: "owner", role: "admin", disabled: false };

function isoTime(offsetMinutes) {
  return new Date(Date.now() + offsetMinutes * 60_000).toISOString().slice(0, 19) + "Z";
}

function linkToken(seed) {
  return `naim_ll_${seed.repeat(64).slice(0, 64)}`;
}

// A small in-memory controller for the login link API.
function createLinkController() {
  const state = {
    links: [{
      id: 7,
      label: "Night shift",
      created_at: isoTime(-180),
      expires_at: isoTime(60 * 21),
      max_uses: 3,
      use_count: 1,
      uses_left: 2,
      last_used_at: isoTime(-30),
      last_used_ip: "203.0.113.24",
      active_session_count: 1,
      status: "active",
    }],
    nextId: 8,
    requests: [],
  };
  const json = (route, status, payload) =>
    route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
  async function handle(route) {
    const request = route.request();
    const method = request.method();
    const path = new URL(request.url()).pathname.replace(/^.*\/api\/v1\/auth\/login-links/, "");
    const body = request.postData() ? request.postDataJSON() : null;
    state.requests.push({ method, path, body });
    if (path === "" && method === "GET") {
      return json(route, 200, { items: state.links });
    }
    if (path === "" && method === "POST") {
      const id = state.nextId++;
      const token = linkToken(String(id));
      const link = {
        id,
        label: body.label || "",
        created_at: isoTime(0),
        expires_at: isoTime(body.hours * 60),
        max_uses: body.max_uses,
        use_count: 0,
        uses_left: body.max_uses,
        last_used_at: null,
        last_used_ip: null,
        active_session_count: 0,
        status: "active",
      };
      state.links.unshift(link);
      return json(route, 201, {
        link,
        token,
        login_url: `http://127.0.0.1:4174/login-link#${token}`,
        token_visible_once: true,
      });
    }
    const match = path.match(/^\/(\d+)$/);
    if (match && method === "DELETE") {
      const link = state.links.find((item) => item.id === Number(match[1]));
      state.links = state.links.filter((item) => item !== link);
      return json(route, 200, { revoked: true, sessions_revoked: link.active_session_count });
    }
    return json(route, 405, { status: "method_not_allowed" });
  }
  return { state, handle };
}

async function openAccess(page, controller, authState = { user: OWNER }) {
  await installApiFixtures(page);
  await page.addInitScript(() => {
    window.copiedText = [];
    Object.defineProperty(navigator, "clipboard", {
      configurable: true,
      value: { writeText: async (text) => { window.copiedText.push(text); } },
    });
  });
  await page.route("**/api/v1/auth/state", (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ authenticated: true, setup_required: false, login_link: null, ...authState }),
  }));
  if (controller) {
    await page.route(/\/api\/v1\/auth\/login-links(\/|$)/, controller.handle);
  }
  await page.goto("/access");
  await expect(page.getByRole("heading", { name: "User profile" })).toBeVisible();
}

// Screenshots for the review document. NAIM_LOGIN_LINK_GALLERY names the folder.
async function capture(page, testInfo, name, locator = null) {
  const gallery = process.env.NAIM_LOGIN_LINK_GALLERY;
  if (!gallery) {
    return;
  }
  const { mkdir } = await import("node:fs/promises");
  for (const colorScheme of ["dark", "light"]) {
    await mkdir(`${gallery}/${colorScheme}`, { recursive: true });
    await page.emulateMedia({ colorScheme });
    const path = `${gallery}/${colorScheme}/${testInfo.project.name}-${name}.png`;
    if (locator) {
      await locator.screenshot({ path });
    } else {
      await page.screenshot({ path, fullPage: true });
    }
  }
  await page.emulateMedia({ colorScheme: null });
}

function linksSection(page) {
  return page.locator("#access-login-links");
}

async function expectNoOverflow(page) {
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth + 1)).toBe(true);
}

test("the owner creates a login link that is shown once", async ({ page }, testInfo) => {
  const controller = createLinkController();
  await openAccess(page, controller);
  const section = linksSection(page);
  await expect(section.getByRole("heading", { name: "Login links" })).toBeVisible();
  await expect(section.getByTestId("login-link-card")).toHaveCount(1);
  await expect(section.getByText("1 of 3")).toBeVisible();
  await expect(section.getByText(/from 203\.0\.113\.24/)).toBeVisible();
  await expect(page.getByLabel("Valid for (hours)")).toHaveValue("24");
  await expect(page.getByLabel("Sign-ins")).toHaveValue("1");

  await page.getByLabel("Valid for (hours)").fill("0");
  await expect(section.getByText("Hours must be from 1 to 168.")).toBeVisible();
  await expect(section.getByRole("button", { name: "Create login link" })).toBeDisabled();
  await page.getByLabel("Valid for (hours)").fill("169");
  await expect(section.getByText("Hours must be from 1 to 168.")).toBeVisible();
  await page.getByLabel("Sign-ins").fill("101");
  await expect(section.getByText("Uses must be from 1 to 100.")).toBeVisible();

  await page.getByLabel("Valid for (hours)").fill("2");
  await page.getByLabel("Sign-ins").fill("1");
  await page.getByLabel("Note (optional)").fill("Support visit");
  await section.getByRole("button", { name: "Create login link" }).click();
  const created = section.locator(".login-link-created");
  await expect(created).toContainText("It is not shown again");
  await expect(created.locator("code")).toHaveText(/\/login-link#naim_ll_[0-9a-f]{64}$/);
  const post = controller.state.requests.find((item) => item.method === "POST");
  expect(post.body).toEqual({ hours: 2, max_uses: 1, label: "Support visit" });
  await expect(section.getByTestId("login-link-card")).toHaveCount(2);
  await expect(section.getByText("Support visit")).toBeVisible();
  await expect(page.getByLabel("Note (optional)")).toHaveValue("");
  await created.getByRole("button", { name: "Copy link" }).click();
  await expect(created.getByText("Link copied.")).toBeVisible();
  const copied = await page.evaluate(() => window.copiedText);
  expect(copied[0]).toMatch(/\/login-link#naim_ll_[0-9a-f]{64}$/);
  await expectNoOverflow(page);
  await capture(page, testInfo, "create", section);
  await created.getByRole("button", { name: "Hide link" }).click();
  await expect(created).toHaveCount(0);
  await capture(page, testInfo, "list", section);
});

test("revoking a link ends its sessions", async ({ page }, testInfo) => {
  const controller = createLinkController();
  await openAccess(page, controller);
  const section = linksSection(page);
  await section.getByRole("button", { name: "Revoke" }).click();
  const dialog = page.getByRole("dialog");
  await expect(dialog).toContainText("The sessions that were opened with it end at once.");
  await dialog.getByRole("button", { name: "Revoke link" }).click();
  await expect(page.getByText("The login link is revoked. 1 session ended.")).toBeVisible();
  await expect(section.getByText("No login links")).toBeVisible();
  expect(controller.state.requests.some((item) => item.method === "DELETE" && item.path === "/7")).toBe(true);
  await expectNoOverflow(page);
  await capture(page, testInfo, "revoked");
});

test("a login link signs in and keeps the token out of the URL", async ({ page }, testInfo) => {
  const token = linkToken("c4");
  const redeemRequests = [];
  let signedIn = false;
  await installApiFixtures(page);
  await page.route("**/api/v1/auth/state", (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify(signedIn
      ? {
          authenticated: true,
          setup_required: false,
          user: OWNER,
          login_link: { link_id: 7, owner: "owner", expires_at: isoTime(60 * 5) },
        }
      : { authenticated: false, setup_required: false, user: null, login_link: null }),
  }));
  await page.route("**/api/v1/auth/login-links/redeem", (route) => {
    redeemRequests.push({ url: route.request().url(), body: route.request().postDataJSON() });
    signedIn = true;
    return route.fulfill({
      contentType: "application/json",
      body: JSON.stringify({ user: OWNER, login_link: { link_id: 7, owner: "owner", expires_at: isoTime(60 * 5) } }),
    });
  });
  await page.goto(`/login-link#${token}`);
  const banner = page.getByRole("status", { name: "Login link session" });
  await expect(banner).toContainText("Signed in by a login link of owner, until");
  expect(redeemRequests).toHaveLength(1);
  expect(redeemRequests[0].body).toEqual({ token });
  expect(redeemRequests[0].url).not.toContain(token);
  expect(page.url()).not.toContain(token);
  expect(await page.evaluate(() => window.location.hash)).toBe("");
  await expectNoOverflow(page);
  await capture(page, testInfo, "banner");

  await page.goto("/access");
  await expect(page.getByRole("heading", { name: "User profile" })).toBeVisible();
  await expect(page.getByText("Login link session", { exact: true })).toBeVisible();
  await expect(page.locator("#access-login-links")).toHaveCount(0);
  await expect(page.locator("#access-users")).toHaveCount(0);
  await expect(page.locator("#access-keys")).toHaveCount(0);
  await expect(page.getByRole("link", { name: "Login links" })).toHaveCount(0);
  await expect(page.getByText("A login link session cannot change SSH keys.")).toBeVisible();
  await expect(page.getByRole("button", { name: "Add SSH key" })).toBeDisabled();
  await capture(page, testInfo, "link-session-access");
});

test("an expired, used or wrong link shows one message", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  await page.route("**/api/v1/auth/state", (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ authenticated: false, setup_required: false, user: null }),
  }));
  let status = 403;
  await page.route("**/api/v1/auth/login-links/redeem", (route) => route.fulfill({
    status,
    contentType: "application/json",
    body: JSON.stringify(status === 429
      ? { status: "too_many_attempts" }
      : { status: "login_link_invalid", message: "The login link is expired, revoked, used up or not valid." }),
  }));
  await page.goto(`/login-link#${linkToken("d5")}`);
  await expect(page.getByRole("heading", { name: "The login link did not work" })).toBeVisible();
  await expect(page.getByRole("alert")).toContainText("expired, revoked, used up or not valid");
  await expect(page.getByRole("link", { name: "Go to the sign-in page" })).toBeVisible();
  expect(page.url()).not.toContain("naim_ll_");
  await expectNoOverflow(page);
  await capture(page, testInfo, "expired");

  // A new document each time: a change of the fragment alone does not load the page.
  status = 429;
  await page.goto("about:blank");
  await page.goto(`/login-link#${linkToken("e6")}`);
  await expect(page.getByRole("alert")).toContainText("Too many failed attempts");

  // A link without a valid token does not call the controller.
  await page.goto("about:blank");
  await page.goto("/login-link#not-a-token");
  await expect(page.getByRole("alert")).toContainText("not valid");
});

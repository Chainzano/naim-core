import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";

const HASH_A = "a1".repeat(32);
const HASH_B = "b2".repeat(32);

function sqlTime(offsetMinutes) {
  return new Date(Date.now() + offsetMinutes * 60_000).toISOString().slice(0, 19).replace("T", " ");
}

function inviteToken(seed) {
  return `naim_inv_${seed.repeat(64).slice(0, 64)}`;
}

// A small in-memory controller for the user administration API.
function createAdminController() {
  const user = (id, username, role, extra = {}) => ({
    id,
    username,
    role,
    disabled: false,
    created_at: sqlTime(-60 * 24 * 30),
    updated_at: sqlTime(-60),
    last_login_at: sqlTime(-30),
    passkey_count: 1,
    active_session_count: 0,
    ...extra,
  });
  const state = {
    users: [
      user(1, "root-admin", "admin", { active_session_count: 1, passkey_count: 2 }),
      user(2, "alice", "user", { active_session_count: 2 }),
      user(3, "bob", "training_operator", { disabled: true, passkey_count: 0, last_login_at: null }),
    ],
    invites: [{
      id: 4,
      kind: "registration",
      target_user_id: null,
      created_by_user_id: 1,
      expires_at: sqlTime(45),
      created_at: sqlTime(-15),
      used_by_user_id: null,
      used_at: null,
      revoked_at: null,
    }],
    sessions: {
      1: [{ id: "c3".repeat(32), session_kind: "web", plane_name: null, created_at: sqlTime(-30), expires_at: sqlTime(60 * 12), last_used_at: sqlTime(-1) }],
      2: [
        { id: HASH_A, session_kind: "web", plane_name: null, created_at: sqlTime(-120), expires_at: sqlTime(60 * 10), last_used_at: sqlTime(-5) },
        { id: HASH_B, session_kind: "ssh", plane_name: "lt-cypher-ai", created_at: sqlTime(-90), expires_at: sqlTime(60), last_used_at: null },
      ],
    },
    passkeys: {
      1: [
        { id: 10, credential_id: "cm9vdC1hZG1pbi1rZXktMQ", transports: ["internal"], created_at: sqlTime(-60 * 24 * 30), last_used_at: sqlTime(-30) },
        { id: 12, credential_id: "cm9vdC1hZG1pbi1rZXktMg", transports: ["usb", "nfc"], created_at: sqlTime(-60 * 24), last_used_at: null },
      ],
      2: [{ id: 11, credential_id: "YWxpY2UtbGFwdG9wLWtleQ", transports: ["internal", "hybrid"], created_at: sqlTime(-60 * 24 * 7), last_used_at: sqlTime(-120) }],
    },
    nextInviteId: 5,
    requests: [],
    lastAdministrator: false,
  };
  const json = (route, status, payload) =>
    route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
  const newInvite = (targetUserId) => {
    const id = state.nextInviteId++;
    const invite = {
      id,
      kind: targetUserId ? "recovery" : "registration",
      target_user_id: targetUserId,
      created_by_user_id: 1,
      expires_at: sqlTime(60),
      created_at: sqlTime(0),
      used_by_user_id: null,
      used_at: null,
      revoked_at: null,
    };
    state.invites.push(invite);
    const token = inviteToken(String(id));
    return {
      invite: { ...invite, token, registration_url: `http://127.0.0.1:4174/register/${token}` },
      token_visible_once: true,
    };
  };
  async function handle(route) {
    const request = route.request();
    const method = request.method();
    const path = new URL(request.url()).pathname.replace(/^.*\/api\/v1\/auth/, "");
    const body = request.postData() ? request.postDataJSON() : null;
    state.requests.push({ method, path, body });
    if (path === "/invites" && method === "GET") {
      return json(route, 200, { items: state.invites.filter((invite) => !invite.revoked_at) });
    }
    if (path === "/invites" && method === "POST") {
      return json(route, 200, newInvite(null));
    }
    const inviteMatch = path.match(/^\/invites\/(\d+)$/);
    if (inviteMatch && method === "DELETE") {
      const invite = state.invites.find((item) => item.id === Number(inviteMatch[1]));
      invite.revoked_at = sqlTime(0);
      return json(route, 200, { revoked: true });
    }
    if (path === "/users" && method === "GET") {
      return json(route, 200, { items: state.users });
    }
    const userMatch = path.match(/^\/users\/(\d+)(?:\/([a-z-]+))?(?:\/(.+))?$/);
    if (!userMatch) {
      return route.fallback();
    }
    const userId = Number(userMatch[1]);
    const resource = userMatch[2] || "";
    const item = userMatch[3] ? decodeURIComponent(userMatch[3]) : "";
    const target = state.users.find((entry) => entry.id === userId);
    if (!target) {
      return json(route, 404, { status: "not_found", message: "user not found" });
    }
    if (!resource && method === "PATCH") {
      const activeAdmins = state.users.filter((entry) => entry.role === "admin" && !entry.disabled);
      const losesAdmin = target.role === "admin" && (body.role && body.role !== "admin" || body.disabled === true);
      if (losesAdmin && activeAdmins.length === 1) {
        return json(route, 409, { status: "last_administrator", message: "at least one active administrator is required" });
      }
      Object.assign(target, body, { updated_at: sqlTime(0) });
      if (body.disabled === true) {
        state.sessions[userId] = [];
        target.active_session_count = 0;
      }
      return json(route, 200, { user: target });
    }
    if (resource === "sessions" && method === "GET") {
      return json(route, 200, { items: state.sessions[userId] || [] });
    }
    if (resource === "sessions" && method === "DELETE") {
      const before = (state.sessions[userId] || []).length;
      state.sessions[userId] = item ? (state.sessions[userId] || []).filter((session) => session.id !== item) : [];
      const revoked = before - state.sessions[userId].length;
      target.active_session_count = state.sessions[userId].length;
      return json(route, 200, { revoked });
    }
    if (resource === "passkeys" && method === "GET") {
      return json(route, 200, { items: state.passkeys[userId] || [] });
    }
    if (resource === "passkeys" && method === "DELETE") {
      state.passkeys[userId] = (state.passkeys[userId] || []).filter((passkey) => String(passkey.id) !== item);
      target.passkey_count = state.passkeys[userId].length;
      return json(route, 200, { deleted: true });
    }
    if (resource === "recovery-invite" && method === "POST") {
      if (target.disabled) {
        return json(route, 409, { status: "user_disabled", message: "enable the user before account recovery" });
      }
      return json(route, 200, newInvite(userId));
    }
    return json(route, 405, { status: "method_not_allowed" });
  }
  return { state, handle };
}

async function openAdminAccess(page, controller, user = { id: 1, username: "root-admin", role: "admin", disabled: false }) {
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
    body: JSON.stringify({ authenticated: true, setup_required: false, user }),
  }));
  if (controller) {
    await page.route(/\/api\/v1\/auth\/(users|invites)(\/|$)/, controller.handle);
  }
  await page.goto("/access");
  await expect(page.getByRole("heading", { name: "User profile" })).toBeVisible();
}

// Screenshots for the review document. NAIM_ACCESS_GALLERY names the folder.
async function capture(page, testInfo, name, locator = null) {
  const gallery = process.env.NAIM_ACCESS_GALLERY;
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

function usersSection(page) {
  return page.locator("#access-users");
}

function userCard(page, username) {
  return usersSection(page).locator(".user-admin-card").filter({
    has: page.getByText(new RegExp(`^${username}( \\(you\\))?$`)),
  });
}

async function expectNoOverflow(page) {
  expect(await page.evaluate(() => document.documentElement.scrollWidth <= innerWidth + 1)).toBe(true);
}

test("user administration lists users and keeps the last administrator", async ({ page }, testInfo) => {
  const controller = createAdminController();
  await openAdminAccess(page, controller);
  const section = usersSection(page);
  await expect(section.getByRole("heading", { name: "Users", exact: true })).toBeVisible();
  await expect(page.getByRole("navigation", { name: "Access sections" }).getByRole("link", { name: "Users", exact: true })).toBeVisible();
  await expect(userCard(page, "root-admin")).toContainText("(you)");
  await expect(userCard(page, "bob")).toContainText("Disabled");
  await expect(userCard(page, "alice")).toContainText("Active");
  await expect(page.getByLabel("Role of alice")).toHaveValue("user");
  await expectNoOverflow(page);
  await capture(page, testInfo, "users", section);

  await page.getByLabel("Role of alice").selectOption("admin");
  await expect(section.getByRole("status")).toContainText("alice is now Administrator.");
  expect(controller.state.requests).toContainEqual({ method: "PATCH", path: "/users/2", body: { role: "admin" } });

  // Two administrators now exist. Make alice a user again, then try to demote the last one.
  await page.getByLabel("Role of alice").selectOption("user");
  await expect(section.getByRole("status")).toContainText("alice is now User.");
  await page.getByLabel("Role of root-admin").selectOption("user");
  const dialog = page.getByRole("dialog");
  await expect(dialog).toContainText("You lose access to user administration");
  await dialog.getByRole("button", { name: "Change my role" }).click();
  await expect(section.getByRole("alert")).toContainText("At least one active administrator is necessary");
  await expect(page.getByLabel("Role of root-admin")).toHaveValue("admin");
  await expect(page.getByRole("heading", { name: "User profile" })).toBeVisible();
  await capture(page, testInfo, "last-administrator-error", section);
});

test("an administrator disables and enables a user", async ({ page }) => {
  const controller = createAdminController();
  await openAdminAccess(page, controller);
  await page.getByRole("button", { name: "Disable alice" }).click();
  const dialog = page.getByRole("dialog");
  await expect(dialog).toContainText("access keys and MCP keys of the user stop working");
  await dialog.getByRole("button", { name: "Disable user" }).click();
  await expect(userCard(page, "alice")).toContainText("Disabled");
  expect(controller.state.requests).toContainEqual({ method: "PATCH", path: "/users/2", body: { disabled: true } });

  await page.getByRole("button", { name: "Enable alice" }).click();
  await expect(userCard(page, "alice")).toContainText("Active");
  expect(controller.state.requests).toContainEqual({ method: "PATCH", path: "/users/2", body: { disabled: false } });

  await page.getByRole("button", { name: "Disable root-admin" }).click();
  await expect(page.getByRole("dialog")).toContainText("You are signed in as this user");
  await page.getByRole("dialog").getByRole("button", { name: "Disable user" }).click();
  await expect(usersSection(page).getByRole("alert")).toContainText("At least one active administrator is necessary");
});

test("an administrator revokes sessions, removes a passkey and creates a recovery link", async ({ page }, testInfo) => {
  const controller = createAdminController();
  await openAdminAccess(page, controller);
  const section = usersSection(page);
  await page.getByRole("button", { name: "Sessions and passkeys of alice" }).click();
  const detail = page.locator("#access-user-detail");
  await expect(detail.getByRole("heading", { name: "Sessions and passkeys: alice" })).toBeVisible();
  const sessions = detail.getByRole("group", { name: "Sessions of alice" });
  await expect(sessions.locator("article")).toHaveCount(2);
  await expect(sessions).toContainText("plane lt-cypher-ai");
  await expect(detail.getByRole("group", { name: "Passkeys of alice" })).toContainText("internal, hybrid");
  await expectNoOverflow(page);
  await capture(page, testInfo, "user-detail", section);

  await detail.getByRole("button", { name: `Revoke session ${HASH_B.slice(0, 12)}…` }).click();
  await expect(sessions.locator("article")).toHaveCount(1);
  expect(controller.state.requests).toContainEqual({ method: "DELETE", path: `/users/2/sessions/${HASH_B}`, body: null });

  await detail.getByRole("button", { name: "Remove passkey #11" }).click();
  await page.getByRole("dialog").getByRole("button", { name: "Remove passkey" }).click();
  await expect(detail.getByRole("group", { name: "Passkeys of alice" })).toContainText("No passkeys");
  await expect(userCard(page, "alice").locator(".user-admin-facts")).toContainText("Passkeys0");

  await detail.getByRole("button", { name: "Create recovery link" }).click();
  const link = section.locator(".access-one-time-link");
  await expect(link).toContainText("Recovery link for alice");
  await expect(link.locator("code")).toHaveText(/\/register\/naim_inv_5{64}$/);
  await link.getByRole("button", { name: "Copy link" }).click();
  await expect(link).toContainText("Link copied.");
  expect(await page.evaluate(() => window.copiedText)).toEqual([
    `http://127.0.0.1:4174/register/${inviteToken("5")}`,
  ]);
  await expect(section.locator(".list-card").filter({ hasText: "Recovery invite #5" })).toContainText("for alice");
  await capture(page, testInfo, "recovery-link", section);

  await detail.getByRole("button", { name: "Revoke all sessions" }).click();
  await page.getByRole("dialog").getByRole("button", { name: "Revoke all sessions" }).click();
  await expect(sessions).toContainText("No active sessions");
  expect(controller.state.requests).toContainEqual({ method: "DELETE", path: "/users/2/sessions", body: null });

  await link.getByRole("button", { name: "Hide link" }).click();
  await expect(link).toHaveCount(0);
});

test("a disabled user gets no recovery link and shows empty lists", async ({ page }, testInfo) => {
  const controller = createAdminController();
  await openAdminAccess(page, controller);
  await page.getByRole("button", { name: "Sessions and passkeys of bob" }).click();
  const detail = page.locator("#access-user-detail");
  await expect(detail).toContainText("No active sessions");
  await expect(detail).toContainText("No passkeys");
  await expect(detail.getByRole("button", { name: "Create recovery link" })).toBeDisabled();
  await capture(page, testInfo, "user-detail-empty", usersSection(page));
});

test("a registration link is shown once and the invite list has no links", async ({ page }, testInfo) => {
  const controller = createAdminController();
  await openAdminAccess(page, controller);
  const section = usersSection(page);
  await expect(section.locator(".list-card").filter({ hasText: "Registration invite #4" })).toContainText("active");
  await expect(section).not.toContainText("naim_inv_");

  await section.getByRole("button", { name: "Create registration link" }).click();
  const link = section.locator(".access-one-time-link");
  await expect(link).toContainText("Registration link");
  await expect(link).toContainText("It is not shown again");
  await link.getByRole("button", { name: "Copy link" }).click();
  expect(await page.evaluate(() => window.copiedText)).toEqual([
    `http://127.0.0.1:4174/register/${inviteToken("5")}`,
  ]);
  await expect(section.locator(".list-card").filter({ hasText: "Registration invite #5" })).not.toContainText("naim_inv_");
  await expectNoOverflow(page);
  await capture(page, testInfo, "registration-link", section);

  await page.reload();
  await expect(section.getByRole("heading", { name: "Users", exact: true })).toBeVisible();
  await expect(section.locator(".list-card").filter({ hasText: "Registration invite #5" })).toBeVisible();
  await expect(section.locator(".access-one-time-link")).toHaveCount(0);
  await expect(section).not.toContainText("naim_inv_");

  await section.getByRole("button", { name: "Revoke invite #4" }).click();
  await page.getByRole("dialog").getByRole("button", { name: "Revoke invite" }).click();
  await expect(section.getByRole("status")).toContainText("Invite #4 is revoked.");
  await expect(section.locator(".list-card").filter({ hasText: "Registration invite #4" })).toHaveCount(0);
});

test("a 403 is a permission error and does not sign out", async ({ page }, testInfo) => {
  await openAdminAccess(page, null);
  await page.route(/\/api\/v1\/auth\/users$/, (route) => route.fulfill({
    status: 403,
    contentType: "application/json",
    body: JSON.stringify({ status: "forbidden", message: "administrator browser session required" }),
  }));
  await usersSection(page).getByRole("button", { name: "Refresh users" }).click();
  await expect(usersSection(page).getByRole("alert")).toHaveText(
    "Permission denied: administrator browser session required",
  );
  await expect(page.getByRole("heading", { name: "User profile" })).toBeVisible();
  await expect(page.getByRole("heading", { name: "Sign in with a passkey" })).toHaveCount(0);
  await capture(page, testInfo, "permission-error", usersSection(page));
});

test("the Users section is only for administrators", async ({ page }) => {
  await openAdminAccess(page, null, { id: 9, username: "operator", role: "user", disabled: false });
  await expect(page.getByRole("navigation", { name: "Access sections" }).getByRole("link", { name: "Users", exact: true })).toHaveCount(0);
  await expect(usersSection(page)).toHaveCount(0);
  await expect(page.getByText("Used for SSH challenge sign-in")).toBeVisible();
  await expect(page.getByText("Used for protected plane API access")).toHaveCount(0);
});

async function openSignedOut(page, { setupRequired = false } = {}) {
  await page.route("**/api/v1/auth/state", (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ authenticated: false, setup_required: setupRequired }),
  }));
}

async function captureBegin(page, method) {
  const bodies = [];
  await page.route(`**/api/v1/auth/${method}/begin`, (route) => {
    bodies.push(route.request().postDataJSON());
    return route.fulfill({
      status: 400,
      contentType: "application/json",
      body: JSON.stringify({ status: "bad_request", message: "test stop before the passkey prompt" }),
    });
  });
  return bodies;
}

test("bootstrap and invite registration use passkeys only", async ({ page }, testInfo) => {
  await openSignedOut(page, { setupRequired: true });
  const bootstrapBodies = await captureBegin(page, "bootstrap");
  await page.goto("/");
  await expect(page.getByRole("heading", { name: "Create the first admin" })).toBeVisible();
  await expect(page.getByLabel("Password")).toHaveCount(0);
  await page.getByLabel("Username", { exact: true }).fill("root-admin");
  await page.getByRole("button", { name: "Create admin" }).click();
  await expect(page.getByRole("alert")).toContainText("test stop");
  expect(bootstrapBodies).toEqual([{ username: "root-admin" }]);

  await page.unroute("**/api/v1/auth/state");
  await openSignedOut(page);
  const token = inviteToken("7");
  await page.route(`**/api/v1/auth/invite/${token}`, (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ valid: true, invite: { id: 7, kind: "registration", target_user_id: null } }),
  }));
  const registerBodies = await captureBegin(page, "register");
  await page.goto(`/register/${token}`);
  await expect(page.getByRole("heading", { name: "Complete invite registration" })).toBeVisible();
  await expect(page.getByLabel("Password")).toHaveCount(0);
  await page.getByLabel("Username", { exact: true }).fill("carol");
  await expectNoOverflow(page);
  await capture(page, testInfo, "register");
  await page.getByRole("button", { name: "Register user" }).click();
  await expect(page.getByRole("alert")).toContainText("test stop");
  expect(registerBodies).toEqual([{ invite_token: token, username: "carol" }]);
});

test("a recovery invite hides the username and an unknown invite is refused", async ({ page }, testInfo) => {
  await openSignedOut(page);
  const token = inviteToken("8");
  await page.route(`**/api/v1/auth/invite/${token}`, (route) => route.fulfill({
    contentType: "application/json",
    body: JSON.stringify({ valid: true, invite: { id: 8, kind: "recovery", target_user_id: 2, username: "alice" } }),
  }));
  const registerBodies = await captureBegin(page, "register");
  await page.goto(`/register/${token}`);
  await expect(page.getByRole("heading", { name: "Recover account access" })).toBeVisible();
  await expect(page.getByText("Register a new passkey for the user alice")).toBeVisible();
  await expect(page.getByLabel("Username", { exact: true })).toHaveCount(0);
  await expectNoOverflow(page);
  await capture(page, testInfo, "recovery");
  await page.getByRole("button", { name: "Register passkey" }).click();
  await expect(page.getByRole("alert")).toContainText("test stop");
  expect(registerBodies).toEqual([{ invite_token: token }]);

  const unknown = inviteToken("9");
  await page.route(`**/api/v1/auth/invite/${unknown}`, (route) => route.fulfill({
    status: 404,
    contentType: "application/json",
    body: JSON.stringify({ valid: false, invite: null }),
  }));
  await page.goto(`/register/${unknown}`);
  await expect(page.getByRole("alert")).toContainText("The invite is missing, expired, revoked or already used");
  await expect(page.getByRole("button", { name: "Register user" })).toBeDisabled();
  await capture(page, testInfo, "invite-invalid");
});

test("the plane knowledge merge toggle does not claim access control", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  await page.goto("/planes/new");
  await expect(page.getByRole("heading", { name: "New plane", exact: true })).toBeVisible();
  const steps = page.getByRole("navigation", { name: "Plane editor steps" });
  await steps.getByRole("button", { name: "Features", exact: true }).click();
  const toggle = page.getByRole("button", { name: /^Skip knowledge merge/ });
  await expect(toggle).toBeVisible();
  await expect(toggle).toHaveAccessibleName(/does not control access: plane APIs always need a credential/);
  await expect(page.getByRole("button", { name: /Protected Plane/ })).toHaveCount(0);
  await expectNoOverflow(page);
  await capture(page, testInfo, "plane-features");
});

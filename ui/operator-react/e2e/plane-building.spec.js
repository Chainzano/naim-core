import axe from "axe-core";
import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";

// Screens of the building section for the design review, when BUILDING_REVIEW_DIR is set.
const reviewDir = process.env.BUILDING_REVIEW_DIR || "";

// A large office: 640 agents in 4 roles, 18 offices of up to 40 desks.
const ROLES = [["analysis", 0, 288], ["action", 10, 192], ["review", 20, 112], ["writer", 30, 48]];

// Tools of each effect: the Hands floor draws a machine for each of the first eight.
const TOOLS = {
  knowledge_search: { effect: "read" },
  signal_history: { effect: "read" },
  ticket_note: { effect: "knowledge_write" },
  queue_sort: { effect: "internal" },
  mail_send: { effect: "external" },
  ticket_close: { effect: "dangerous" },
  file_delete: { effect: "dangerous" },
  cluster_read: { effect: "read" },
  zz_spare: { effect: "internal" },
};

function largeOffice() {
  const agents = [];
  let index = 0;
  for (const [role, , count] of ROLES) {
    for (let number = 0; number < count; number += 1, index += 1) {
      const pick = (index * 37) % 100;
      const state = pick < 63 ? "working" : pick < 67 ? "waiting" : pick < 70 ? "failed" : "idle";
      const room =
        state === "idle" ? "rest"
          : state !== "working" ? "infer"
            : index % 53 === 0 ? "room:Hands"
              : index % 41 === 1 ? "task-board"
                : index % 67 === 2 ? "knowledge" : "infer";
      agents.push({ id: `${role}-${String(number + 1).padStart(3, "0")}`, role, state, room, task_id: null, tokens: 100 });
    }
  }
  return {
    plane: "demoapp-support-eu",
    instance: "office-demoapp-support-eu",
    settings: { limits: { max_agents: 640, max_active_workers: 512 }, tools: TOOLS },
    roles: ROLES.map(([name, priority]) => ({ name, priority })),
    orchestrator: { state: "working", room: "orchestrator", goal_id: "goal-1" },
    rooms: [],
    agents,
    goals: [
      { id: "goal-1", state: "running", text: "Answer the support queue of the night." },
      { id: "goal-2", state: "needs_input", text: "Close the old tickets.", question: "Which tickets are old?" },
    ],
    tasks: [
      ...Array.from({ length: 397 }, (_, n) => ({ id: `t-r-${n}`, state: "ready" })),
      ...Array.from({ length: 424 }, (_, n) => ({ id: `t-l-${n}`, state: "leased" })),
      ...Array.from({ length: 1360 }, (_, n) => ({ id: `t-d-${n}`, state: "done" })),
    ],
    approvals: [
      { id: "approval-1", kind: "action", goal_id: "goal-1", state: "pending", summary: "action-001 wants to send a mail" },
      { id: "approval-2", kind: "action", goal_id: "goal-1", state: "pending", summary: "action-002 wants to close a ticket" },
    ],
    // The list has only the tasks of open goals; the counts also count the
    // tasks of closed goals.
    task_counts: { todo: 397, doing: 424, done: 4180 },
    active_workers: 400,
    last_seq: 10,
  };
}

const desiredState = {
  plane_name: "demoapp-support-eu",
  plane_mode: "llm",
  instances: [
    { name: "infer-demoapp-support", role: "infer", node_name: "p-14-n02", environment: {} },
    { name: "infer-replica-0", role: "infer", node_name: "p-14-n03", gpu_device: "0", environment: {} },
    { name: "infer-replica-1", role: "infer", node_name: "p-02-n11", gpu_device: "1", environment: {} },
    { name: "infer-replica-2", role: "infer", node_name: "p-26-n07", gpu_device: "0", environment: {} },
  ],
};

async function mockBuilding(page, office, { desiredOffice = null, orders = [], refusal = null } = {}) {
  await installApiFixtures(page);
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") {
      return json({ items: [{ name: "demoapp-support-eu", state: "running", plane_mode: "llm", generation: 4, applied_generation: 4 }] });
    }
    if (path === "/api/v1/planes/demoapp-support-eu/office-workorder" && route.request().method() === "PUT") {
      const order = route.request().postDataJSON();
      orders.push(order);
      if (refusal) return route.fulfill({ status: 409, contentType: "application/json", body: JSON.stringify(refusal) });
      const roles = desiredOffice.roles.map((role) => ({ ...role, agents: order.agents[role.name] ?? role.agents }));
      for (const [name, agents] of Object.entries(order.agents)) if (!roles.some((role) => role.name === name)) roles.push({ name, agents });
      desiredOffice = { ...desiredOffice, roles, limits: { ...desiredOffice.limits, max_agents: 10 } };
      return json({ status: "ok", changed: true, restart_required: true });
    }
    if (path === "/api/v1/planes/demoapp-support-eu") {
      return json({
        name: "demoapp-support-eu",
        plane_name: "demoapp-support-eu",
        state: "running",
        desired_state: desiredState,
        desired_state_v2: { version: 2, plane_name: "demoapp-support-eu", plane_mode: "llm", office: desiredOffice || { enabled: Boolean(office) } },
      });
    }
    if (path === "/api/v1/planes/demoapp-support-eu/interaction/status") {
      return json({ plane_name: "demoapp-support-eu", plane_state: "running", ready: true, served_model_name: "Qwen4 · llama.cpp" });
    }
    if (office && path === "/api/v1/planes/demoapp-support-eu/office") return json(office);
    if (office && path === "/api/v1/planes/demoapp-support-eu/office/log") return json({ log: [] });
    if (office && path === "/api/v1/planes/demoapp-support-eu/office/events") {
      await new Promise((resolve) => setTimeout(resolve, 400));
      return json({ events: [], last_seq: 10 });
    }
    return route.fallback();
  });
}

async function shot(page, testInfo, name, part = ".plane-detail-page", block = "start") {
  if (!reviewDir) return;
  await page.locator(part).first().evaluate((element, where) => element.scrollIntoView({ block: where }), block);
  await page.evaluate(() => new Promise((resolve) => requestAnimationFrame(() => requestAnimationFrame(resolve))));
  await page.screenshot({ path: `${reviewDir}/${name}-${testInfo.project.name}.png` });
}

// The drawings that cross a wall: each shape of a room must be inside the
// frame of the room and must not cross a partition of the room. The frames
// and the shapes are compared on the screen, with the transforms applied.
async function wallCrossings(page) {
  return page.evaluate(() => {
    const shapes = "rect, circle, ellipse, path, line, polygon, polyline, text";
    const found = [];
    for (const room of document.querySelectorAll(".pb-building .pb-room")) {
      const frame = room.querySelector(":scope > .pb-room-frame").getBoundingClientRect();
      const walls = [...room.querySelectorAll(".pb-partition")].map((line) => line.getBoundingClientRect().left);
      for (const shape of room.querySelectorAll(shapes)) {
        if (shape.matches(".pb-room-frame, .pb-partition")) continue;
        const box = shape.getBoundingClientRect();
        if (!box.width && !box.height) continue;
        const outside = box.left < frame.left - 0.5 || box.right > frame.right + 0.5 || box.top < frame.top - 0.5 || box.bottom > frame.bottom + 0.5;
        const crosses = walls.some((wall) => box.left < wall - 0.5 && box.right > wall + 0.5);
        if (!outside && !crosses) continue;
        const owner = shape.closest("[data-tool], [class*='office-'], .art-person, [class*='pb-']");
        found.push({
          room: room.getAttribute("aria-label") || room.querySelector(".pb-room-title")?.textContent,
          shape: `${shape.tagName}.${shape.getAttribute("class") || ""}`,
          owner: owner ? `${owner.tagName}.${owner.getAttribute("class") || ""}${owner.dataset?.tool ? `[${owner.dataset.tool}]` : ""}` : "",
          text: shape.tagName === "text" ? shape.textContent : "",
          why: outside ? "outside" : "partition",
          box: [box.left, box.top, box.right, box.bottom].map((value) => Math.round(value)),
          frame: [frame.left, frame.top, frame.right, frame.bottom].map((value) => Math.round(value)),
        });
      }
    }
    return found;
  });
}

const isPhone = (testInfo) => testInfo.project.name.startsWith("phone-");

test("the plane page shows the building section and its rooms are the tabs", async ({ page }, testInfo) => {
  test.skip(isPhone(testInfo), "a phone shows the tab strip");
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
  await mockBuilding(page, largeOffice());
  await page.goto("/planes/demoapp-support-eu");
  const building = page.getByRole("group", { name: "Building of demoapp-support-eu" });
  await expect(building).toBeVisible();
  await expect(building).toContainText("640 agents · 18 offices · 16 drawn · 2 collapsed");
  await expect(building).toContainText("ANALYSIS · OFFICE 1");
  await expect(building).toContainText("2 MORE OFFICES · 1 FLOOR");
  await expect(building).toContainText("3 papers wait for you");
  await expect(page.locator(".art-person")).not.toHaveCount(0);
  // The machines of the tools: the reading tools on the left, the dangerous tools on the right.
  await expect(page.locator(".pb-machine")).toHaveCount(8);
  await expect(page.locator(".pb-machine").first()).toHaveAttribute("data-tool", "cluster_read");
  await expect(page.locator(".pb-machine").last()).toHaveAttribute("data-tool", "file_delete");
  await expect(building).toContainText("+1 tools");
  // The board shows the task counts of the office: done in the last 24 hours.
  await expect(building).toContainText("Done 24h");
  await expect(building).toContainText("4180");
  // A large office: only the machines move.
  await expect(page.locator(".pb-building")).not.toHaveClass(/is-lively/);
  // No desk, machine, person or label crosses a wall of its room.
  expect(await wallCrossings(page)).toEqual([]);
  await expect(page.getByRole("tab")).toHaveCount(4);
  // The engine room is the Status tab and is open at the start.
  await expect(page.getByRole("tab", { name: /^Status/ })).toHaveAttribute("aria-selected", "true");
  await expect(building).toContainText("inf…lica-2");
  await shot(page, testInfo, "building-status");
  await shot(page, testInfo, "building-lower", ".pb-building", "end");

  // The reception is the Interaction tab. Firefox cannot scroll to an SVG group for a click: click its frame.
  await page.getByRole("tab", { name: /^Interaction/ }).locator(".pb-room-frame").click();
  await expect(page.locator("section.interaction-panel")).toBeVisible();
  // The knowledge floor is the Knowledge tab; the keyboard selects it.
  await page.getByRole("tab", { name: /^Knowledge/ }).focus();
  await page.keyboard.press("Enter");
  await expect(page.getByRole("tab", { name: /^Knowledge/ })).toHaveAttribute("aria-selected", "true");
  // A role office opens the Office tab. People sit in the middle of the room: click its free corner.
  await page.locator(".pb-room[data-tab='office'] .pb-room-frame").first().click({ position: { x: 6, y: 40 } });
  await expect(page.getByRole("tab", { name: /^Office/ })).toHaveAttribute("aria-selected", "true");
  // The building is the drawing of the office: the Office tab under it has the
  // panels of the office and no second building.
  await expect(page.getByRole("heading", { name: /Office alarms/ })).toBeVisible();
  await expect(page.getByRole("img", { name: /Agent office building/ })).toHaveCount(0);
  await expect(page.getByRole("heading", { name: /Key board/ })).toBeVisible();
  await shot(page, testInfo, "building-office", ".pb-section");
  await shot(page, testInfo, "office-tab", ".office-tab");
});

// Two free agents go to their desks and one agent goes to the task board.
function movedOffice(office) {
  const moved = JSON.parse(JSON.stringify(office));
  const resting = moved.agents.filter((agent) => agent.room === "rest").slice(0, 2);
  const seated = moved.agents.filter((agent) => agent.room === "infer" && agent.role === "analysis").slice(0, 1);
  for (const agent of resting) Object.assign(agent, { state: "working", room: "infer" });
  for (const agent of seated) agent.room = "task-board";
  return { moved, ids: [...resting, ...seated].map((agent) => agent.id) };
}

async function mockMove(page) {
  const first = largeOffice();
  const { moved, ids } = movedOffice(first);
  let reads = 0;
  let told = false;
  await mockBuilding(page, first);
  await page.route("**/api/v1/planes/demoapp-support-eu/office", (route) => {
    reads += 1;
    return route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(reads === 1 ? first : moved) });
  });
  // After the first read the office tells that an agent changed: the building
  // reads the state again.
  await page.route("**/api/v1/planes/demoapp-support-eu/office/events**", async (route) => {
    await new Promise((resolve) => setTimeout(resolve, 400));
    const events = !told && reads >= 1 ? [{ seq: 11, kind: "agent", payload: { id: ids[0] } }] : [];
    told = told || events.length > 0;
    return route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify({ events, last_seq: told ? 11 : 10 }) });
  });
  return ids;
}

test("agents walk between the desks, the rest room and the task board", async ({ page }, testInfo) => {
  test.skip(isPhone(testInfo), "a phone shows the tab strip");
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
  const ids = await mockMove(page);
  await page.goto("/planes/demoapp-support-eu");
  await expect(page.getByRole("group", { name: "Building of demoapp-support-eu" })).toContainText("640 agents");
  // An office event makes the building read the state again: three agents move, and they walk.
  const walkers = page.locator(".pb-walker");
  await expect(walkers).toHaveCount(3, { timeout: 8_000 });
  for (const id of ids) await expect(page.locator(`.pb-walker[data-agent="${id}"]`)).toHaveCount(1);
  await shot(page, testInfo, "building-walk", ".pb-section");
  await expect(walkers).toHaveCount(0, { timeout: 8_000 });
  // At the end the two agents sit at their desks.
  for (const id of ids.slice(0, 2)) {
    await expect(page.locator("svg.pb-building title").filter({ hasText: new RegExp(`^${id} · `) })).toHaveText(`${id} · ${id.split("-")[0]} · working`);
  }
});

// A small office like SampleApp: 4 universal agents, and each goal of one task
// closes with its task, so the state lists no task. A universal agent has the
// role of its task while it works.
function fabriOffice() {
  const office = largeOffice();
  office.agents = [
    { id: "agent-7", role: "action", home_role: "universal", state: "working", room: "infer", task_id: "t-2", tokens: 10 },
    { id: "agent-8", role: "analysis", home_role: "universal", state: "working", room: "infer", task_id: "t-1", tokens: 10 },
    { id: "agent-9", role: "universal", home_role: "universal", state: "idle", room: "agent:agent-9", task_id: null, tokens: 10 },
    { id: "agent-10", role: "universal", home_role: "universal", state: "idle", room: "agent:agent-10", task_id: null, tokens: 10 },
  ];
  office.roles = [{ name: "analysis", priority: 0 }, { name: "audit", priority: 5 }, { name: "action", priority: 10 }];
  office.tasks = [];
  office.task_counts = { todo: 0, doing: 1, done: 310 };
  office.approvals = [];
  office.goals = [];
  office.active_workers = 1;
  return office;
}

test("a small office moves its people, counts the done tasks, and the Rest room opens the Office tab without a second building", async ({ page }, testInfo) => {
  test.skip(isPhone(testInfo), "a phone shows the tab strip");
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
  await mockBuilding(page, fabriOffice());
  await page.goto("/planes/demoapp-support-eu");
  const building = page.getByRole("group", { name: "Building of demoapp-support-eu" });
  // The agents that work on a task stay in the one universal office.
  await expect(building).toContainText("4 agents · 1 office ·");
  await expect(building).toContainText("UNIVERSAL · OFFICE 1");
  await expect(building).not.toContainText(/(ACTION|ANALYSIS) · OFFICE/);
  await expect(page.locator("svg.pb-building title").filter({ hasText: /^agent-7 · / })).toHaveText("agent-7 · action · working");
  // An agent at its desk has the colour of the role of its task, not the
  // colour of the universal office.
  const headFill = (id) =>
    page.locator("svg.pb-building g").filter({ has: page.locator("title", { hasText: new RegExp(`^${id} · `) }) }).last().locator(".office-head").first().getAttribute("fill");
  const [action, analysis, free] = await Promise.all([headFill("agent-7"), headFill("agent-8"), headFill("agent-9")]);
  expect(new Set([action, analysis, free]).size).toBe(3);
  await expect(building).toContainText("Done 24h");
  await expect(building).toContainText("310");
  await expect(page.locator(".pb-building")).toHaveClass(/is-lively/);
  await shot(page, testInfo, "building-small");
  // The Rest room is a part of the Office room.
  await page.locator(".pb-room[data-tab='office'] .pb-room-frame").first().click({ position: { x: 6, y: 40 } });
  await expect(page.getByRole("tab", { name: /^Office/ })).toHaveAttribute("aria-selected", "true");
  await expect(page.getByRole("heading", { name: /Office alarms/ })).toBeVisible();
  await expect(page.locator(".office-building")).toHaveCount(0);
  await expect(page.locator(".pb-building")).toHaveCount(1);
  await shot(page, testInfo, "building-small-office", ".office-tab");
});

test("with reduced motion the agents go to the new place at once", async ({ page }, testInfo) => {
  test.skip(isPhone(testInfo), "a phone shows the tab strip");
  await page.emulateMedia({ reducedMotion: "reduce" });
  const ids = await mockMove(page);
  await page.goto("/planes/demoapp-support-eu");
  const desk = page.locator("svg.pb-building title").filter({ hasText: new RegExp(`^${ids[0]} · `) });
  await expect(desk).toHaveText(new RegExp(`^${ids[0]} · .* · working$`), { timeout: 8_000 });
  await expect(page.locator(".pb-walker")).toHaveCount(0);
});

test("a link opens a room of the building", async ({ page }) => {
  await mockBuilding(page, largeOffice());
  await page.goto("/planes/demoapp-support-eu?tab=interaction");
  await expect(page.getByRole("tab", { name: /^Interaction/ })).toHaveAttribute("aria-selected", "true");
  await expect(page.locator("section.interaction-panel")).toBeVisible();
});

test("a plane without an office has the engine room, the reception and the knowledge floor", async ({ page }, testInfo) => {
  test.skip(isPhone(testInfo), "a phone shows the tab strip");
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
  await mockBuilding(page, null);
  await page.goto("/planes/demoapp-support-eu");
  const building = page.getByRole("group", { name: "Building of demoapp-support-eu" });
  await expect(building).toContainText("no office");
  await expect(page.getByRole("tab")).toHaveCount(3);
  await expect(page.getByRole("tab", { name: /Office/ })).toHaveCount(0);
  await shot(page, testInfo, "building-no-office", ".pb-section");
});

test("the size buttons make the building smaller and fit it on a wide screen", async ({ page }, testInfo) => {
  test.skip(!testInfo.project.name.startsWith("desktop-"), "a wide screen only");
  await page.setViewportSize({ width: 2560, height: 1440 });
  await mockBuilding(page, largeOffice());
  await page.goto("/planes/demoapp-support-eu");
  const sizes = page.getByRole("group", { name: "Size of the building" });
  const drawing = page.locator(".pb-building");
  // Wait for the office: the building gets its floors from it.
  await expect(page.getByRole("group", { name: "Building of demoapp-support-eu" })).toContainText("640 agents");
  await expect(sizes.getByRole("button", { name: "100%" })).toHaveAttribute("aria-pressed", "true");
  await sizes.getByRole("button", { name: "60%" }).click();
  await expect(sizes.getByRole("button", { name: "60%" })).toHaveAttribute("aria-pressed", "true");
  const smaller = await drawing.boundingBox();
  await sizes.getByRole("button", { name: "100%" }).click();
  await expect(sizes.getByRole("button", { name: "100%" })).toHaveAttribute("aria-pressed", "true");
  const full = await drawing.boundingBox();
  // At full size the large office is higher than the screen.
  expect(full.height).toBeGreaterThan(1440);
  await shot(page, testInfo, "building-full", ".pb-section");
  expect(smaller.width / full.width).toBeCloseTo(0.6, 1);
  // The smaller drawing is in the center of the column.
  const column = await page.locator(".pb-section").boundingBox();
  expect(Math.abs((smaller.x - column.x) - (column.x + column.width - smaller.x - smaller.width))).toBeLessThan(4);

  await sizes.getByRole("button", { name: "Fit screen" }).click();
  await expect(sizes.getByRole("button", { name: "Fit screen" })).toHaveAttribute("aria-pressed", "true");
  const fit = await drawing.boundingBox();
  // The whole building goes on the screen: its height is the screen height less the page header.
  expect(fit.height).toBeLessThan(1440);
  expect(fit.height).toBeGreaterThan(1440 * 0.7);
  // The walking people stay on the drawing.
  const walkers = await page.locator(".pb-walker-layer").boundingBox();
  expect(Math.abs(walkers.width - fit.width)).toBeLessThan(2);
  await shot(page, testInfo, "building-fit", ".pb-section");

  // The browser keeps the choice.
  await page.reload();
  await expect(page.getByRole("group", { name: "Size of the building" }).getByRole("button", { name: "Fit screen" })).toHaveAttribute("aria-pressed", "true");
});

test("a phone shows the rooms as a tab strip", async ({ page }, testInfo) => {
  test.skip(!isPhone(testInfo), "only a phone has the tab strip");
  await mockBuilding(page, largeOffice());
  await page.goto("/planes/demoapp-support-eu");
  await expect(page.locator(".tab-strip").getByRole("tab")).toHaveCount(4);
  await expect(page.locator(".pb-building")).toHaveCount(0);
  await shot(page, testInfo, "building-phone", ".tab-strip");
});

test("the building section has no serious WCAG A/AA violations", async ({ page }) => {
  await mockBuilding(page, largeOffice());
  await page.addInitScript(axe.source);
  await page.goto("/planes/demoapp-support-eu");
  await expect(page.getByRole("tab", { name: /^Status/ })).toBeVisible();
  const violations = await page.evaluate(async () => {
    const result = await window.axe.run(document, { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } });
    return result.violations
      .filter(({ impact }) => impact === "serious" || impact === "critical")
      .map(({ id, nodes }) => ({ id, targets: nodes.slice(0, 5).map(({ target }) => target.join(" ")) }));
  });
  expect(violations).toEqual([]);
});

// A small office for the blueprint: the fixed agents of the desired state
// are at most 16 for a role and 32 in all.
function smallOffice() {
  const office = largeOffice();
  const agents = [
    ["analysis-001", "analysis", "working", "infer"], ["analysis-002", "analysis", "idle", "rest"], ["analysis-003", "analysis", "working", "infer"],
    ["action-001", "action", "working", "infer"], ["action-002", "action", "waiting", "infer"], ["review-001", "review", "idle", "rest"],
  ];
  return {
    ...office,
    roles: [
      { name: "analysis", priority: 0, prompt: "Analyse the queue.", tools: ["search"], approved: 1 },
      { name: "action", priority: 10, prompt: "Close the tickets.", tools: ["ticket_close"], approved: 1 },
      { name: "review", priority: 20, prompt: "Review the answers.", tools: [], approved: 1 },
    ],
    agents: agents.map(([id, role, state, room]) => ({ id, role, state, room, task_id: null, tokens: 1 })),
    tasks: office.tasks.slice(0, 30),
    active_workers: 3,
  };
}

const desiredOffice = {
  enabled: true,
  limits: { max_agents: 8, max_active_workers: 4 },
  tools: { search: { effect: "read" }, ticket_close: { effect: "dangerous", risk: "normal" } },
  roles: [{ name: "action", prompt: "Close the tickets.", tools: ["ticket_close"], priority: 10, agents: 2 }],
};

test("the blueprint shows a work order in the building and signs it", async ({ page }, testInfo) => {
  test.skip(isPhone(testInfo), "a phone shows the tab strip");
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
  const orders = [];
  await mockBuilding(page, smallOffice(), { desiredOffice, orders });
  await page.goto("/planes/demoapp-support-eu");
  await expect(page.getByRole("group", { name: "Building of demoapp-support-eu" })).toContainText("6 agents");
  await page.getByRole("button", { name: "Blueprint · work order" }).click();
  await expect(page.getByRole("button", { name: "Blueprint · work order" })).toHaveAttribute("aria-pressed", "true");
  const order = page.getByRole("region", { name: /^Work order/ });
  await expect(order.getByLabel("action", { exact: true })).toHaveValue("2");
  await expect(order.getByLabel("analysis", { exact: true })).toHaveValue("0");
  await expect(order.getByRole("button", { name: "Sign the work order" })).toBeDisabled();

  // Two new analysts are outlines; one agent of the action office leaves.
  await order.getByLabel("analysis", { exact: true }).selectOption("5");
  await order.getByLabel("action", { exact: true }).selectOption("1");
  await expect(page.locator(".pb-ghost")).toHaveCount(2);
  await expect(page.locator(".pb-leaving")).toHaveCount(1);
  await expect(order).toContainText("+2 new");
  await expect(order).toContainText("−1 leave");
  await expect(page.locator(".pb-building")).toHaveClass(/is-blueprint/);
  await shot(page, testInfo, "building-blueprint", ".pb-section");

  // The validator limits: the fixed agents must fit the agent limit.
  await order.getByLabel("Agent limit").fill("4");
  await expect(order.getByRole("alert")).toContainText("exceed the agent limit");
  await expect(order.getByRole("button", { name: "Sign the work order" })).toBeDisabled();
  await shot(page, testInfo, "building-blueprint-problem", ".pb-work-order");
  await order.getByLabel("Agent limit").fill("8");
  await order.getByRole("button", { name: "Sign the work order" }).click();
  await expect(order.getByRole("status")).toContainText("The work order is signed. The office uses it after the next restart");
  // The order has only the changed roles. Another person changed the agent
  // limit: the form shows the new value, and nothing is open to sign.
  await expect(order.getByLabel("Agent limit")).toHaveValue("10");
  await expect(order.getByLabel("analysis", { exact: true })).toHaveValue("5");
  await expect(order.getByRole("button", { name: "Sign the work order" })).toBeDisabled();
  await shot(page, testInfo, "building-blueprint-signed", ".pb-work-order");
  expect(orders).toEqual([{ agents: { action: 1, analysis: 5 } }]);
  expect(await seriousViolations(page)).toEqual([]);
  await page.getByRole("button", { name: "Close the blueprint" }).click();
  await expect(page.locator(".pb-ghost")).toHaveCount(0);
});

test("a refused work order shows the reason of the controller", async ({ page }, testInfo) => {
  test.skip(isPhone(testInfo), "a phone shows the tab strip");
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
  const message = "The order names a role that only the running office knows, and the office did not answer.";
  await mockBuilding(page, smallOffice(), { desiredOffice, refusal: { status: "office_unavailable", message } });
  await page.goto("/planes/demoapp-support-eu");
  await page.getByRole("button", { name: "Blueprint · work order" }).click();
  const order = page.getByRole("region", { name: /^Work order/ });
  await order.getByLabel("analysis", { exact: true }).selectOption("3");
  await order.getByRole("button", { name: "Sign the work order" }).click();
  await expect(order.getByRole("alert")).toHaveText(message);
  await expect(order.getByLabel("analysis", { exact: true })).toHaveValue("3");
  await shot(page, testInfo, "building-blueprint-refused", ".pb-work-order");
});

async function seriousViolations(page) {
  await page.addScriptTag({ content: axe.source });
  return page.evaluate(async () => {
    const result = await window.axe.run(document, { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa"] } });
    return result.violations
      .filter(({ impact }) => impact === "serious" || impact === "critical")
      .map(({ id, nodes }) => ({ id, targets: nodes.slice(0, 5).map(({ target }) => target.join(" ")) }));
  });
}

import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";

// Screens of the office for the design review, when OFFICE_REVIEW_DIR is set.
const reviewDir = process.env.OFFICE_REVIEW_DIR || "";

const officeState = {
  plane: "alpha",
  instance: "office-alpha",
  settings: { limits: { max_agents: 6, max_active_workers: 4 } },
  roles: [
    { name: "researcher", priority: 0 },
    { name: "operator", priority: 10 },
    { name: "writer", priority: 50 },
    { name: "reviewer", priority: 100 },
  ],
  orchestrator: { state: "merging", room: "orchestrator", goal_id: "goal-1" },
  rooms: [
    { id: "orchestrator", name: "Orchestrator office", kind: "office", occupants: ["orchestrator"] },
    { id: "task-board", name: "Task board", kind: "office", occupants: ["agent-3"] },
    { id: "infer", name: "Infer", kind: "module", occupants: ["agent-1"] },
    { id: "knowledge", name: "Knowledge Vault", kind: "module", occupants: [] },
    { id: "skills", name: "Skills", kind: "module", occupants: [] },
    { id: "interaction", name: "Interaction", kind: "module", occupants: [] },
    { id: "room:Hands", name: "Hands", kind: "plane", occupants: ["agent-2"] },
    { id: "agent:agent-1", name: "agent-1", kind: "agent", occupants: [] },
    { id: "agent:agent-2", name: "agent-2", kind: "agent", occupants: [] },
    { id: "agent:agent-3", name: "agent-3", kind: "agent", occupants: [] },
    { id: "agent:agent-4", name: "agent-4", kind: "agent", occupants: ["agent-4"] },
  ],
  agents: [
    { id: "agent-1", role: "researcher", state: "working", room: "infer", task_id: "task-1", tokens: 1840 },
    { id: "agent-2", role: "operator", state: "waiting", room: "room:Hands", task_id: "task-2", tokens: 920 },
    { id: "agent-3", role: "reviewer", state: "working", room: "task-board", task_id: "task-3", tokens: 410 },
    { id: "agent-4", role: "writer", state: "idle", room: "agent:agent-4", task_id: null, tokens: 2300 },
  ],
  goals: [
    {
      id: "goal-1",
      state: "running",
      origin: "operator",
      text: "Prepare the evening scene and report the open defects of the release.",
      card_state: "ready",
      card_title: "Evening scene and release defects",
      card_summary: "Set the evening light scene and list the defects that are still open in the release.",
      created_at: Date.UTC(2026, 11, 8, 17, 42),
      updated_at: Date.UTC(2026, 11, 8, 17, 44),
      task_count: 3,
      done_count: 1,
      rounds: 1,
      tokens: 5120,
    },
    {
      id: "goal-2",
      state: "needs_input",
      origin: "sampleapp",
      text: "SampleApp sampleapp.streaming-risk-assessment (analysis-7)",
      question: "Which shop do you use for filters?",
      card_state: "pending",
      created_at: Date.UTC(2026, 11, 8, 17, 40),
    },
    {
      id: "goal-3",
      state: "done",
      origin: "operator",
      text: "Collect the weather for tomorrow.",
      card_state: "ready",
      card_title: "Weather for tomorrow",
      card_summary: "Find the forecast for tomorrow and say if rain is likely.",
      created_at: Date.UTC(2026, 11, 8, 9, 15),
      updated_at: Date.UTC(2026, 11, 8, 9, 16),
      task_count: 1,
      done_count: 1,
      result: [
        "## Weather for tomorrow",
        "",
        "**Light rain** after 15:00. Take an umbrella.",
        "",
        "| Time | Temperature | Rain |",
        "|---|---|---|",
        "| 09:00 | 2 °C | no |",
        "| 15:00 | 4 °C | yes |",
        "",
        "- Wind: 3 m/s",
        "- Source: `weather-module`",
      ].join("\n"),
    },
    {
      id: "goal-4",
      state: "done",
      origin: "sampleapp",
      text: "SampleApp sampleapp.event-pattern.admission (analysis-12)",
      card_state: "ready",
      card_title: "Admission analysis of node events",
      card_summary: "Decide whether the node inventory events go into the signal pipeline.",
      created_at: Date.UTC(2026, 11, 8, 8, 5),
      updated_at: Date.UTC(2026, 11, 8, 8, 6),
      task_count: 1,
      done_count: 1,
      // A goal with a result schema answers with JSON.
      result: JSON.stringify({
        aggregate_interval_seconds: 3600,
        confidence: 0.92,
        contradicting_event_ids: [],
        disposition: "aggregate",
        policy_ttl_seconds: 86400,
        reason: "Node inventory MODIFIED events for sampleapp-worker nodes are routine cluster housekeeping. 14932 events over 10 days at stable INFO severity with no operational degradation.",
        signal_role: "routine",
        supporting_event_ids: ["evt-eeeae31e622ffb80133029c2", "evt-9172bf5840229ba6de2a90b3"],
      }),
    },
  ],
  tasks: [
    { id: "task-1", kind: "app", role: "researcher", title: "Classify the request", origin: "sampleapp", state: "leased", owner: "agent-1", created_at: 1 },
    { id: "task-8", kind: "app", role: "reviewer", title: "Check the answer", origin: "sampleapp", state: "ready", created_at: 2 },
    { id: "task-9", kind: "app", role: "writer", title: "Write the summary", origin: "sampleapp", state: "ready", created_at: 3 },
  ],
  approvals: [
    {
      id: "approval-1",
      kind: "action",
      goal_id: "goal-1",
      state: "pending",
      summary: "agent-2 wants to run file_delete on /data/old-reports",
      check_reason: "The files are older than one year and have a copy in the Knowledge Vault.",
    },
  ],
  active_workers: 3,
  last_seq: 40,
};

const officeLog = [
  { seq: 31, kind: "goal", payload: { id: "goal-1", state: "planning", text: "Prepare the evening scene" } },
  { seq: 33, kind: "message", payload: { from: "orchestrator", to: "agent-1", kind: "handoff", text: "Find the open defects of release 47." } },
  { seq: 35, kind: "action", payload: { agent_id: "agent-2", tool: "device_action", state: "approved", policy: "office.policies.external.allow[0]" } },
  { seq: 36, kind: "action", payload: { agent_id: "agent-2", tool: "device_action", state: "refused", reason: "the policies do not permit garage_door" } },
  { seq: 38, kind: "message", payload: { from: "agent-3", to: "user", kind: "question", text: "Which shop do you use for filters?" } },
  { seq: 40, kind: "approval", payload: { id: "approval-1", kind: "action", state: "pending", summary: "agent-2 wants to run file_delete" } },
];

// The Office tab draws the office only when the plane page has no building
// section: on a screen of 640 px or less. These tests check that drawing.
test.beforeEach(async ({ page }, testInfo) => {
  if (!testInfo.project.name.startsWith("phone-")) await page.setViewportSize({ width: 600, height: 1000 });
});

async function mockOffice(page, posts) {
  await installApiFixtures(page);
  let eventCalls = 0;
  await page.route("**/api/v1/**", async (route) => {
    const request = route.request();
    const path = new URL(request.url()).pathname;
    const json = (payload, status = 200) =>
      route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") {
      return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm", generation: 3, applied_generation: 3 }] });
    }
    if (path === "/api/v1/planes/alpha") {
      return json({
        name: "alpha",
        plane_name: "alpha",
        state: "running",
        desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm", office: { enabled: true } },
      });
    }
    if (path === "/api/v1/planes/alpha/office") return json(officeState);
    if (path === "/api/v1/planes/alpha/office/log") return json({ log: officeLog });
    if (path === "/api/v1/planes/alpha/office/events") {
      eventCalls += 1;
      if (eventCalls === 1) {
        return json({
          events: [
            { seq: 41, kind: "message", payload: { from: "agent-1", to: "reviewer", kind: "result", text: "Three defects are open." } },
          ],
          last_seq: 41,
        });
      }
      await new Promise((resolve) => setTimeout(resolve, 400));
      return json({ events: [], last_seq: 41 });
    }
    if (path.startsWith("/api/v1/planes/alpha/office/") && request.method() === "POST") {
      posts.push({ path, body: request.postDataJSON() });
      return json({ ok: true }, path.endsWith("/goals") ? 201 : 200);
    }
    return route.fallback();
  });
}

test("the plane office shows the building, goals, approvals and the shared log", async ({ page }, testInfo) => {
  const posts = [];
  await mockOffice(page, posts);
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();

  const building = page.getByRole("img", { name: /Agent office building/ });
  await expect(building).toBeVisible();
  await expect(page.locator(".office-room-label", { hasText: "Hands" })).toBeVisible();
  await expect(page.locator(".office-agent")).toHaveCount(4);
  await expect(page.locator(".office-orchestrator")).toHaveCount(1);
  // The model call of agent-1 and the work of the orchestrator happen at desks
  // with a lit screen; the free agent-4 sits on the sofa of the Rest room.
  await expect(page.locator(".office-orchestrator .office-pose.is-desk")).toHaveCount(1);
  await expect(page.locator(".office-agent", { hasText: "A1" }).locator(".office-pose.is-desk")).toHaveCount(1);
  // The building section above the tab draws desks too: count the screens of the office building.
  await expect(page.locator(".office-building .office-screen.is-lit")).toHaveCount(2);
  await expect(page.locator(".office-agent", { hasText: "A4" }).locator(".office-pose.is-sofa")).toHaveCount(1);
  await expect(page.locator(".office-key", { hasText: "A1" })).toContainText("Work office 1");
  await expect(page.locator(".office-room-label", { hasText: /Machine|Infer/ })).toHaveCount(0);
  // The task board has one card for each open task; the leased task is green.
  await expect(page.locator(".office-board-card")).toHaveCount(3);
  await expect(page.locator(".office-board-card.is-leased")).toHaveCount(1);
  await expect(page.getByRole("log", { name: "Office shared log" })).toContainText("device_action refused — the policies do not permit garage_door");
  await expect(page.getByRole("log", { name: "Office shared log" })).toContainText("agent-1 → reviewer");
  await expect(page.locator(".office-key", { hasText: "A2" })).toContainText("Hands");
  await expect(page.locator(".office-key.is-home", { hasText: "A4" })).toContainText("Rest room");
  await expect(page.locator(".office-key", { hasText: "A1" })).toContainText("researcher · P0");
  // The legend shows the roles of this office in the order of priority.
  await expect(page.locator(".office-legend li")).toHaveText([/orchestrator/, /researcher/, /operator/, /writer/, /reviewer/, /Lamp over the head/]);
  // Application turns: the leased turn first, then the waiting turns by role priority.
  await expect(page.locator(".office-turn")).toHaveText([
    /P0 researcher.*sampleapp: Classify the request.*at the desk of A1/,
    /P50 writer.*sampleapp: Write the summary.*waits for a free agent/,
    /P100 reviewer.*sampleapp: Check the answer.*waits for a free agent/,
  ]);
  await expect(page.getByRole("list", { name: "Office annunciator" }).locator(".annunciator-window.is-red")).toHaveCount(1);
  await expect(page.getByText("Orchestrator check: The files are older")).toBeVisible();
  // A time card shows the punch time, the title and the short summary of the
  // office. The card of a new goal tells that the summary is not ready yet.
  const cards = page.locator(".office-card");
  await expect(cards).toHaveCount(4);
  await expect(cards.first().locator(".office-card-title")).toHaveText("Evening scene and release defects");
  await expect(cards.first().locator(".office-card-band time")).toHaveText(/^\d{2}:\d{2}$/);
  await expect(cards.first().locator(".office-card-summary")).toHaveText(/Set the evening light scene/);
  await expect(cards.nth(1).locator(".office-card-summary.is-writing")).toBeVisible();
  await expect(page.locator(".office-cards")).not.toContainText("goal-1");
  await expect(page.locator(".office-cards .office-result")).toHaveCount(0);
  // The rows of the logbook stand on the ruled lines: 28px rows from the top
  // padding, and the ruled line (20px under the top of a row) is at the
  // baseline of the text or just under it. An empty inline block ends at the
  // baseline. The old lines were 7px above the baseline, through the letters.
  const rows = await page.locator(".office-logbook").evaluate((book) => {
    const top = book.getBoundingClientRect().top;
    return [book.querySelector(".logbook-title"), ...book.querySelectorAll(".office-log li")].map((row) => {
      const probe = document.createElement("span");
      probe.style.cssText = "display:inline-block;width:0;height:0";
      row.prepend(probe);
      const rowTop = row.getBoundingClientRect().top - top;
      const baseline = probe.getBoundingClientRect().bottom - top;
      probe.remove();
      return { grid: Math.round(rowTop - 14) % 28, line: Math.round(rowTop + 20 - baseline) };
    });
  });
  for (const row of rows) {
    expect(row.grid).toBe(0);
    expect(row.line).toBeGreaterThanOrEqual(0);
    expect(row.line).toBeLessThanOrEqual(3);
  }
  if (reviewDir) {
    await page.locator(".office-cards").screenshot({ path: `${reviewDir}/office-goal-cards-${testInfo.project.name}.png` });
    await page.locator(".office-logbook").screenshot({ path: `${reviewDir}/office-logbook-${testInfo.project.name}.png` });
  }

  // A click on a card opens the full goal. The answer of a goal is Markdown:
  // a heading, bold text, a table and a list.
  await cards.nth(2).getByRole("button").click();
  const dialog = page.getByRole("dialog", { name: "Weather for tomorrow" });
  await expect(dialog).toBeVisible();
  await expect(dialog).toContainText("goal-3");
  await expect(dialog).toContainText("Collect the weather for tomorrow.");
  await expect(dialog).toContainText("1 of 1");
  await expect(dialog.getByRole("button", { name: "Cancel goal" })).toHaveCount(0);
  const answer = dialog.locator(".office-result");
  await expect(answer.getByRole("heading", { name: "Weather for tomorrow" })).toBeVisible();
  await expect(answer.locator("strong", { hasText: "Light rain" })).toBeVisible();
  await expect(answer.getByRole("columnheader", { name: "Temperature" })).toBeVisible();
  await expect(answer.getByRole("row")).toHaveCount(3);
  await expect(answer.getByRole("listitem")).toHaveCount(2);
  await expect(answer).not.toContainText("**");
  await expect(answer).not.toContainText("|---");
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/office-goal-dialog-${testInfo.project.name}.png` });
  }
  await page.keyboard.press("Escape");
  await expect(dialog).toHaveCount(0);

  // A JSON answer (a goal with a result schema) shows named fields, not JSON.
  await cards.nth(3).getByRole("button").click();
  const analysis = page.getByRole("dialog", { name: "Admission analysis of node events" });
  const fields = analysis.locator(".office-result");
  const facts = fields.locator(".office-result-facts");
  await expect(facts.locator("dt")).toHaveText(["Aggregate interval", "Confidence", "Disposition", "Policy TTL", "Signal role"]);
  await expect(facts.locator("dd")).toHaveText(["1 h", "92%", "aggregate", "1 day", "routine"]);
  await expect(fields.getByRole("heading", { name: "Reason" })).toBeVisible();
  await expect(fields.locator(".office-result-text")).toContainText("routine cluster housekeeping");
  await expect(fields.locator(".office-result-ids code")).toHaveCount(2);
  await expect(fields.locator(".office-result-none")).toHaveText("none");
  const json = fields.locator(".office-result-json pre");
  await expect(json).toBeHidden();
  expect(await fields.evaluate((node) => node.innerText)).not.toContain('"confidence"');
  await fields.getByText("Show JSON").click();
  await expect(json).toContainText('"confidence": 0.92');
  await fields.getByText("Show JSON").click();
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/office-goal-json-dialog-${testInfo.project.name}.png` });
  }
  await page.keyboard.press("Escape");
  await expect(analysis).toHaveCount(0);

  // The popup of an open goal has the Cancel button.
  await cards.first().getByRole("button").click();
  const running = page.getByRole("dialog", { name: "Evening scene and release defects" });
  await expect(running).toContainText("5,120");
  await running.getByRole("button", { name: "Cancel goal" }).click();
  await expect.poll(() => posts.find((item) => item.path.endsWith("/goals/goal-1/cancel"))?.body).toEqual({});
  await running.getByRole("button", { name: "Close" }).click();
  await expect(running).toHaveCount(0);
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/office-${testInfo.project.name}.png`, fullPage: true });
  }

  await page.getByLabel("Goal", { exact: true }).fill("Check the doors and report which are open.");
  await page.getByRole("button", { name: "Give goal" }).click();
  await expect.poll(() => posts.find((item) => item.path.endsWith("/office/goals"))?.body).toEqual({
    text: "Check the doors and report which are open.",
    origin: "operator",
  });

  await page.getByLabel("Which shop do you use for filters?").fill("The shop on Main Street.");
  await page.getByRole("button", { name: "Answer" }).click();
  await expect.poll(() => posts.find((item) => item.path.endsWith("/goals/goal-2/answer"))?.body).toEqual({
    text: "The shop on Main Street.",
  });

  await page.getByRole("button", { name: "Approve" }).click();
  await expect.poll(() => posts.find((item) => item.path.endsWith("/approvals/approval-1"))?.body).toEqual({
    decision: "approve",
  });

  const overflow = await page.evaluate(() => document.documentElement.scrollWidth - document.documentElement.clientWidth);
  expect(overflow).toBeLessThanOrEqual(1);
});

test("the task board holds at most nine task cards", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  const busy = {
    ...officeState,
    tasks: Array.from({ length: 12 }, (_, index) => ({
      id: `task-${index + 1}`,
      kind: "app",
      role: "researcher",
      title: `Task ${index + 1}`,
      origin: "sampleapp",
      state: index < 2 ? "leased" : "ready",
      created_at: index + 1,
    })),
  };
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm" }] });
    if (path === "/api/v1/planes/alpha") {
      return json({ name: "alpha", plane_name: "alpha", state: "running", desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm", office: { enabled: true } } });
    }
    if (path === "/api/v1/planes/alpha/office") return json(busy);
    if (path === "/api/v1/planes/alpha/office/log") return json({ log: [] });
    if (path === "/api/v1/planes/alpha/office/events") {
      await new Promise((resolve) => setTimeout(resolve, 400));
      return json({ events: [], last_seq: 40 });
    }
    return route.fallback();
  });
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();
  await expect(page.locator(".office-board-card")).toHaveCount(9);
  await expect(page.locator(".office-board-card.is-leased")).toHaveCount(2);
  await expect(page.locator("#office-building-desc")).toContainText("Task board: 9 task cards.");
  if (reviewDir) {
    await page.locator(".office-building").screenshot({ path: `${reviewDir}/office-task-board-full-${testInfo.project.name}.png` });
  }
});

test("the office tab tells when the office does not answer", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  await page.route("**/api/v1/planes**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload, status = 200) =>
      route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm" }] });
    if (path === "/api/v1/planes/alpha") {
      return json({
        name: "alpha",
        plane_name: "alpha",
        state: "running",
        desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm", office: { enabled: true } },
      });
    }
    if (path.startsWith("/api/v1/planes/alpha/office")) {
      return json({ status: "error", error: { code: "office_unavailable", message: "the office did not answer" } }, 503);
    }
    return route.fallback();
  });
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();
  await expect(page.getByText("Office not available")).toBeVisible();
  await expect(page.getByRole("alert")).toBeVisible();
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/office-unavailable-${testInfo.project.name}.png`, fullPage: true });
  }
});

test("a plane without an office has no office tab", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  await page.route("**/api/v1/planes**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") return json({ items: [{ name: "beta", state: "running", plane_mode: "llm" }] });
    if (path === "/api/v1/planes/beta") {
      return json({ name: "beta", plane_name: "beta", state: "running", desired_state_v2: { version: 2, plane_name: "beta", plane_mode: "llm" } });
    }
    return route.fallback();
  });
  await page.goto("/planes/beta");
  await expect(page.getByRole("tab", { name: /Status/ })).toBeVisible();
  await expect(page.getByRole("tab", { name: /Office/ })).toHaveCount(0);
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/no-office-${testInfo.project.name}.png`, fullPage: true });
  }
});

test("an agent walks from the Rest room down the stairs to its new room", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  let eventCalls = 0;
  const moved = {
    ...officeState,
    agents: officeState.agents.map((agent) => (agent.id === "agent-4" ? { ...agent, state: "working", room: "infer" } : agent)),
  };
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm" }] });
    if (path === "/api/v1/planes/alpha") {
      return json({ name: "alpha", plane_name: "alpha", state: "running", desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm", office: { enabled: true } } });
    }
    if (path === "/api/v1/planes/alpha/office") {
      return json(eventCalls >= 1 ? moved : officeState);
    }
    if (path === "/api/v1/planes/alpha/office/log") return json({ log: officeLog });
    if (path === "/api/v1/planes/alpha/office/events") {
      eventCalls += 1;
      if (eventCalls === 1) {
        await new Promise((resolve) => setTimeout(resolve, 600));
        return json({ events: [{ seq: 41, kind: "agent", payload: { id: "agent-4", room: "infer" } }], last_seq: 41 });
      }
      await new Promise((resolve) => setTimeout(resolve, 400));
      return json({ events: [], last_seq: 41 });
    }
    return route.fallback();
  });
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();
  const walker = page.locator(".office-agent", { hasText: "A4" }).locator(".office-person-label");
  await expect(walker).toContainText("A4 →");
  if (reviewDir) {
    await page.screenshot({ path: `${reviewDir}/office-walking-${testInfo.project.name}.png`, fullPage: true });
  }
  await expect(walker).toHaveText(/^A4$/, { timeout: 15_000 });
  await expect(page.locator(".office-agent", { hasText: "A4" }).locator(".office-pose.is-desk.is-working")).toHaveCount(1);
  await expect(page.locator(".office-key", { hasText: "A4" })).toContainText("Work office 2");
  if (reviewDir) {
    await page.locator(".office-building").screenshot({ path: `${reviewDir}/office-seated-${testInfo.project.name}.png` });
  }
});

test("reduced motion stops the idle motion of the office", async ({ page }) => {
  await page.emulateMedia({ reducedMotion: "reduce" });
  await mockOffice(page, []);
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();
  const building = page.locator(".office-building");
  const selectors = [".office-clock-hand", ".office-steam", ".office-pose.is-desk.is-working .office-arm-type"];
  // The desk agents come with the office state, after the building itself.
  for (const selector of selectors) {
    await expect(building.locator(selector).first()).toBeAttached();
  }
  const names = await building.evaluate(
    (svg, list) => list.map((selector) => getComputedStyle(svg.querySelector(selector)).animationName),
    selectors,
  );
  expect(names).toEqual(["none", "none", "none"]);
});

test("the roles of a SampleApp office get their own colors", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  // The roles of the plane sampleapp-demo-shared: two analysis agents and one
  // action agent, as the SampleApp Head workers.
  const sampleapp = {
    ...officeState,
    settings: { limits: { max_agents: 8, max_active_workers: 4 } },
    roles: [
      { name: "analysis", priority: 0, agents: 2 },
      { name: "action", priority: 10, agents: 1 },
      { name: "researcher", priority: 100 },
      { name: "reviewer", priority: 100 },
      { name: "writer", priority: 100 },
    ],
    approvals: [],
    goals: [],
    agents: [
      { id: "agent-6", role: "analysis", state: "working", room: "infer", task_id: "task-1", tokens: 0 },
      { id: "agent-7", role: "analysis", state: "idle", room: "agent:agent-7", task_id: null, tokens: 0 },
      { id: "agent-8", role: "action", state: "working", room: "infer", task_id: "task-2", tokens: 0 },
    ],
    tasks: [
      { id: "task-1", kind: "app", role: "analysis", title: "event-pattern abc", origin: "managed", state: "leased", owner: "agent-6", created_at: 1 },
      { id: "task-2", kind: "app", role: "action", title: "investigation def", origin: "managed", state: "leased", owner: "agent-8", created_at: 2 },
    ],
  };
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm" }] });
    if (path === "/api/v1/planes/alpha") {
      return json({ name: "alpha", plane_name: "alpha", state: "running", desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm", office: { enabled: true } } });
    }
    if (path === "/api/v1/planes/alpha/office") return json(sampleapp);
    if (path === "/api/v1/planes/alpha/office/log") return json({ log: [] });
    if (path === "/api/v1/planes/alpha/office/events") {
      await new Promise((resolve) => setTimeout(resolve, 400));
      return json({ events: [], last_seq: 40 });
    }
    return route.fallback();
  });
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();
  await expect(page.locator(".office-key")).toHaveCount(3);
  await expect(page.locator(".office-legend li")).toHaveText([/orchestrator/, /analysis/, /action/, /researcher/, /reviewer/, /writer/, /Lamp over the head/]);
  const tags = await page.locator(".office-key-tag").evaluateAll((items) => items.map((item) => getComputedStyle(item).backgroundColor));
  const other = "rgb(79, 88, 77)";
  expect(tags[0]).toBe(tags[1]);
  expect(tags[0]).not.toBe(tags[2]);
  expect(tags).not.toContain(other);
  if (reviewDir) {
    await page.locator(".office-building").screenshot({ path: `${reviewDir}/office-sampleapp-roles-${testInfo.project.name}.png` });
    await page.locator(".office-keyboard").screenshot({ path: `${reviewDir}/office-sampleapp-keys-${testInfo.project.name}.png` });
    await page.locator(".office-legend").screenshot({ path: `${reviewDir}/office-sampleapp-legend-${testInfo.project.name}.png` });
  }
});

test("free agents take the sofa, the coffee machine and the cooler, and the rest room counts the others", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  const roles = ["researcher", "writer", "reviewer", "operator", "researcher", "writer", "reviewer"];
  const idle = {
    ...officeState,
    settings: { limits: { max_agents: 8, max_active_workers: 4 } },
    approvals: [],
    goals: [],
    agents: roles.map((role, index) => ({ id: `agent-${index + 1}`, role, state: "idle", room: `agent:agent-${index + 1}`, task_id: null, tokens: 0 })),
  };
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm" }] });
    if (path === "/api/v1/planes/alpha") {
      return json({ name: "alpha", plane_name: "alpha", state: "running", desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm", office: { enabled: true } } });
    }
    if (path === "/api/v1/planes/alpha/office") return json(idle);
    if (path === "/api/v1/planes/alpha/office/log") return json({ log: [] });
    if (path === "/api/v1/planes/alpha/office/events") {
      await new Promise((resolve) => setTimeout(resolve, 400));
      return json({ events: [], last_seq: 40 });
    }
    return route.fallback();
  });
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();
  const poses = page.locator(".office-agent .office-pose");
  // The rest room has six places: the seventh free agent is not drawn, the room counts it.
  await expect(poses).toHaveCount(6);
  await expect(page.locator(".office-agent .office-pose.is-sofa")).toHaveCount(2);
  await expect(page.locator(".office-agent .office-pose.is-coffee")).toHaveCount(1);
  await expect(page.locator(".office-agent .office-pose.is-cooler")).toHaveCount(1);
  await expect(page.locator(".office-agent .office-pose.is-idle")).toHaveCount(2);
  await expect(page.locator(".office-room-label", { hasText: "Rest room · +1" })).toHaveCount(1);
  await expect(page.locator(".office-key.is-home")).toHaveCount(7);
  if (reviewDir) {
    await page.locator(".office-building").screenshot({ path: `${reviewDir}/office-rest-room-${testInfo.project.name}.png` });
  }

  // The coffee drinker holds the cup at the chest and lifts it to the mouth,
  // never over the head.
  const drinker = page.locator(".office-agent .office-pose.is-coffee");
  const cupAt = (activeMs) =>
    drinker.evaluate((pose, time) => {
      for (const element of [pose, ...pose.querySelectorAll("*")]) {
        for (const animation of element.getAnimations()) {
          animation.pause();
          animation.currentTime = time - Number(animation.effect.getTiming().delay || 0);
        }
      }
      const head = pose.querySelector(".office-head").getBoundingClientRect();
      const cup = pose.querySelector(".office-arm-cup .office-cup").getBoundingClientRect();
      return {
        headTop: head.top,
        headMiddle: head.top + head.height / 2,
        headBottom: head.bottom,
        headLeft: head.left,
        headRight: head.right,
        cupX: cup.left + cup.width / 2,
        cupY: cup.top + cup.height / 2,
      };
    }, activeMs);
  const hold = await cupAt(1000);
  expect(hold.cupY).toBeGreaterThan(hold.headBottom);
  if (reviewDir) {
    await page.locator(".office-building").screenshot({ path: `${reviewDir}/office-coffee-hold-${testInfo.project.name}.png` });
  }
  const sip = await cupAt(3750);
  expect(sip.cupY).toBeGreaterThan(sip.headMiddle);
  expect(sip.cupY).toBeLessThan(sip.headBottom + (sip.headBottom - sip.headTop) / 4);
  expect(sip.cupX).toBeGreaterThan(sip.headLeft);
  expect(sip.cupX).toBeLessThan(sip.headRight + 2);
  if (reviewDir) {
    await page.locator(".office-building").screenshot({ path: `${reviewDir}/office-coffee-sip-${testInfo.project.name}.png` });
  }
});

test("the agents of the office show the names of their profiles", async ({ page }, testInfo) => {
  await installApiFixtures(page);
  const profile = (name, hair) => ({ name, speech_style: "Short sentences.", appearance: { hair_color: hair } });
  const universal = {
    ...officeState,
    roles: [{ name: "researcher", priority: 100 }, { name: "writer", priority: 100 }],
    approvals: [],
    goals: [],
    tasks: [],
    agents: [
      { id: "agent-1", role: "researcher", home_role: "universal", slot: 0, state: "working", room: "infer", task_id: "task-1", tokens: 0, profile_state: "ready", profile: profile("Mia", "#CC3322") },
      { id: "agent-2", role: "universal", home_role: "universal", slot: 1, state: "idle", room: "agent:agent-2", task_id: null, tokens: 0, profile_state: "ready", profile: profile("Leo", "#3A6FD8") },
      { id: "agent-3", role: "universal", home_role: "universal", slot: 2, state: "idle", room: "agent:agent-3", task_id: null, tokens: 0, profile_state: "pending", profile: null, profile_text: "Ada: curious." },
    ],
  };
  await page.route("**/api/v1/**", async (route) => {
    const path = new URL(route.request().url()).pathname;
    const json = (payload) => route.fulfill({ status: 200, contentType: "application/json", body: JSON.stringify(payload) });
    if (path === "/api/v1/planes") return json({ items: [{ name: "alpha", state: "running", plane_mode: "llm" }] });
    if (path === "/api/v1/planes/alpha") {
      return json({ name: "alpha", plane_name: "alpha", state: "running", desired_state_v2: { version: 2, plane_name: "alpha", plane_mode: "llm", office: { enabled: true } } });
    }
    if (path === "/api/v1/planes/alpha/office") return json(universal);
    if (path === "/api/v1/planes/alpha/office/log") return json({ log: [] });
    if (path === "/api/v1/planes/alpha/office/events") {
      await new Promise((resolve) => setTimeout(resolve, 400));
      return json({ events: [], last_seq: 40 });
    }
    return route.fallback();
  });
  await page.goto("/planes/alpha");
  await page.getByRole("tab", { name: /Office/ }).click();
  await expect(page.locator(".office-key-tag strong")).toHaveText(["Mia", "Leo", "A3"]);
  if (reviewDir) {
    await page.locator(".office-keyboard").screenshot({ path: `${reviewDir}/office-agent-names-${testInfo.project.name}.png` });
    await page.locator(".office-building").screenshot({ path: `${reviewDir}/office-agent-building-${testInfo.project.name}.png` });
  }
});

import axe from "axe-core";
import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";
import { buildCampus, buildInbox } from "./campusFixture.js";
import { stopMotion } from "./stopMotion.js";

// Screens of the bulk actions for the design review, when BULK_REVIEW_DIR is set.
const reviewDir = process.env.BULK_REVIEW_DIR || "";
const campus = buildCampus();

async function shot(page, testInfo, name, part) {
  if (!reviewDir) return;
  if (part) {
    await page.locator(part).first().evaluate((element) => element.scrollIntoView({ block: "start" }));
    await page.evaluate(() => new Promise((resolve) => requestAnimationFrame(() => requestAnimationFrame(resolve))));
  }
  await page.screenshot({ path: `${reviewDir}/${name}-${testInfo.project.name}.png` });
}

async function seriousViolations(page) {
  await stopMotion(page);
  await page.addScriptTag({ content: axe.source });
  return page.evaluate(async () => {
    const result = await window.axe.run(document, { runOnly: { type: "tag", values: ["wcag2a", "wcag2aa", "wcag21aa"] } });
    return result.violations.filter((item) => ["serious", "critical"].includes(item.impact)).map((item) => `${item.id}: ${item.nodes.length}`);
  });
}

// The campus API with the inbox, the bulk actions, the plane policies and the rollouts.
async function installBulk(page, testInfo, calls, options = {}) {
  if (testInfo.project.name.startsWith("desktop-")) await page.setViewportSize({ width: 1440, height: 900 });
  await installApiFixtures(page);
  let rollouts = [];
  await page.route("**/api/v1/campus**", (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const json = (payload, status = 200) => route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
    if (url.pathname === "/api/v1/campus/inbox") return json(buildInbox(campus, url.searchParams.get("district") || ""));
    if (url.pathname === "/api/v1/campus/inbox/approvals" || url.pathname === "/api/v1/campus/inbox/answers") {
      const body = request.postDataJSON();
      calls.push([url.pathname, body]);
      if (options.refuse) {
        return json({ status: "error", error: { code: "high_risk_needs_rule", message: "approve these items one at a time", details: { items: [{ plane: body.items[0].plane, id: body.items[0].id, reason: "rule_not_in_policy" }] } } }, 409);
      }
      const results = body.items.map((item, index) => ({ ...item, ok: index !== 1, status: index === 1 ? 409 : 200, ...(index === 1 ? { error: "approval_not_pending" } : {}) }));
      return json({ results, done: results.filter((item) => item.ok).length, failed: results.filter((item) => !item.ok).length });
    }
    if (url.pathname === "/api/v1/campus/rollouts" && request.method() === "POST") {
      const body = request.postDataJSON();
      calls.push([url.pathname, body]);
      const rollout = { id: "rollout-1", text: body.text, total: body.planes.length, wave_percent: body.wave_percent, max_failure_percent: 20, state: "running", reason: "", sent: Math.ceil(body.planes.length / 10), failed: 1, waves: [{ index: 1 }], created_at: 1, updated_at: 1 };
      rollouts = [rollout, { id: "rollout-0", text: "Rotate the night logs", total: 40, wave_percent: 25, state: "done", reason: "", sent: 40, failed: 0, waves: [{}, {}, {}, {}] }];
      return json(rollout, 201);
    }
    if (url.pathname === "/api/v1/campus/rollouts") return json({ rollouts });
    if (url.pathname.startsWith("/api/v1/campus/rollouts/")) {
      calls.push([url.pathname, null]);
      const action = url.pathname.split("/").pop();
      rollouts = rollouts.map((item) => (item.id === "rollout-1" ? { ...item, state: action === "pause" ? "paused" : action === "stop" ? "stopped" : "running", reason: action === "pause" ? "operator pause" : "" } : item));
      return json(rollouts[0]);
    }
    return json(campus);
  });
  await page.route(/\/api\/v1\/planes\/[^/]+\/office-policy\/allow$/, (route) => {
    const request = route.request();
    const name = decodeURIComponent(new URL(request.url()).pathname.split("/").at(-3));
    calls.push([`${request.method()} rule ${name}`, request.postDataJSON()]);
    const json = (payload, status = 200) => route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
    return options.refuseRule
      ? json({ status: "bad_request", message: "office policies.dangerous.allow entry must name a tool with effect dangerous" }, 400)
      : json({ status: "ok", changed: true, restart_required: true });
  });
}

test("the inbox groups permits and questions and signs them in groups", async ({ page }, testInfo) => {
  const calls = [];
  await installBulk(page, testInfo, calls);
  await page.goto("/campus/districts/DemoApp%20AI?panel=inbox");
  const inbox = page.locator(".campus-inbox");
  await expect(inbox.getByRole("heading", { name: /^Needs me · / })).toBeVisible();
  const restart = inbox.getByRole("region", { name: /^service_restart: / });
  const remove = inbox.getByRole("region", { name: /^file_delete: / });
  await expect(restart).toContainText("normal risk");
  await expect(remove).toContainText("high risk");
  // High risk: no "Sign all", only one by one or with a rule.
  await expect(remove.getByRole("button", { name: /^Sign all/ })).toHaveCount(0);
  await expect(remove.getByRole("button", { name: "Sign with a rule…" })).toBeVisible();
  await expect(inbox.getByRole("region", { name: /^New roles: / }).getByRole("button", { name: /rule/ })).toHaveCount(0);
  await shot(page, testInfo, "bulk-inbox", ".campus-inbox");

  // A group of normal permits: one signature after a confirmation.
  const restartItems = buildInbox(campus, "DemoApp AI").items.filter((item) => item.tool === "service_restart");
  await restart.getByRole("button", { name: `Sign all ${restartItems.length}` }).click();
  await expect(restart.getByRole("alert")).toContainText(`Sign ${restartItems.length} permits`);
  await restart.getByRole("button", { name: `Sign ${restartItems.length}`, exact: true }).click();
  await expect(inbox.getByRole("status")).toContainText(`Signed ${restartItems.length - 1} items. 1 failed:`);
  expect(calls[0]).toEqual(["/api/v1/campus/inbox/approvals", { decision: "approve", items: restartItems.map(({ plane, id }) => ({ plane, id })) }]);

  // A rule for the high-risk group: the rule goes into the policy of each plane, then the group is signed.
  await remove.getByRole("button", { name: "Sign with a rule…" }).click();
  const form = remove.getByRole("group", { name: "Rule for file_delete" });
  await expect(form.getByRole("checkbox")).toHaveCount(3);
  await form.getByRole("checkbox", { name: "/var/tmp/old-runs" }).uncheck();
  const removeItems = buildInbox(campus, "DemoApp AI").items.filter((item) => item.tool === "file_delete");
  const covered = removeItems.filter((item) => item.arguments.path !== "/var/tmp/old-runs");
  await expect(form).toContainText(`covers ${covered.length} permits of ${removeItems.length}`);
  await shot(page, testInfo, "bulk-rule", ".campus-rule-form");
  calls.length = 0;
  await form.getByRole("button", { name: `Save the rule and sign ${covered.length}` }).click();
  await expect(inbox.getByRole("status")).toContainText("the offices use it after the next restart");
  const rule = { tool: "file_delete", arguments: { path: ["/srv/exports", "/var/cache/models"] } };
  const saved = calls.filter(([path]) => path.startsWith("POST rule "));
  const planes = [...new Set(covered.map((item) => item.plane))];
  // Each plane gets the rule one time.
  expect(saved.map(([path]) => path.slice("POST rule ".length)).sort()).toEqual([...planes].sort());
  for (const [, body] of saved) expect(body).toEqual(rule);
  expect(calls.at(-1)).toEqual(["/api/v1/campus/inbox/approvals", { decision: "approve", items: covered.map(({ plane, id }) => ({ plane, id })), rule }]);

  // One answer for a group of questions.
  const question = inbox.getByRole("region", { name: /^Question: / }).first();
  await question.getByRole("textbox").fill("Use the reports of the last night.");
  calls.length = 0;
  await question.getByRole("button", { name: /^Answer/ }).click();
  await expect(inbox.getByRole("status")).toContainText("Answered");
  expect(calls[0][0]).toBe("/api/v1/campus/inbox/answers");
  expect(calls[0][1].text).toBe("Use the reports of the last night.");
  await shot(page, testInfo, "bulk-answer", ".campus-inbox");
  expect(await seriousViolations(page)).toEqual([]);
});

test("a refused group signature shows the refused items", async ({ page }, testInfo) => {
  const calls = [];
  await installBulk(page, testInfo, calls, { refuse: true });
  await page.goto("/campus/districts/DemoApp%20AI?panel=inbox");
  const restart = page.getByRole("region", { name: /^service_restart: / });
  await restart.getByRole("button", { name: /^Sign all/ }).click();
  await restart.getByRole("button", { name: /^Sign \d+$/ }).click();
  await expect(page.locator(".campus-inbox").getByRole("alert").last()).toContainText("rule_not_in_policy");
  await shot(page, testInfo, "bulk-refused", ".campus-inbox");
});

test("a refused rule shows its reason and signs nothing", async ({ page }, testInfo) => {
  const calls = [];
  await installBulk(page, testInfo, calls, { refuseRule: true });
  await page.goto("/campus/districts/DemoApp%20AI?panel=inbox");
  const remove = page.getByRole("region", { name: /^file_delete: / });
  await remove.getByRole("button", { name: "Sign with a rule…" }).click();
  await remove.getByRole("button", { name: /^Save the rule and sign/ }).click();
  const alert = page.locator(".campus-inbox").getByRole("alert").last();
  await expect(alert).toHaveText(/^Nothing is signed\. demoapp-ai-\S+ did not accept the rule: .* must name a tool with effect dangerous$/);
  expect(await seriousViolations(page)).toEqual([]);
  expect(calls.map(([path]) => path.split(" ")[0])).toEqual(["POST"]);
  await shot(page, testInfo, "bulk-rule-refused", ".campus-inbox");
});

test("the order desk sends a goal to a district in waves and controls the rollout", async ({ page }, testInfo) => {
  const calls = [];
  await installBulk(page, testInfo, calls);
  await page.goto("/campus/districts/DemoApp%20AI");
  const desk = page.getByRole("form", { name: "Order desk" });
  const target = desk.getByLabel("Goal for");
  const withOffice = campus.planes.filter((plane) => plane.district === "DemoApp AI" && plane.office).map((plane) => plane.name);
  await target.selectOption("district");
  await expect(desk.getByRole("button", { name: `Give goal to ${withOffice.length}` })).toBeDisabled();
  await desk.getByLabel("Goal text").fill("Find the risks of the night and plan safe actions.");
  await expect(desk).toContainText(`${Math.ceil(withOffice.length / Math.ceil(withOffice.length / 10))} waves`);
  await desk.getByRole("button", { name: `Give goal to ${withOffice.length}` }).click();
  await expect(desk.getByRole("status")).toContainText(`The goal goes to ${withOffice.length} offices`);
  expect(calls[0]).toEqual(["/api/v1/campus/rollouts", { text: "Find the risks of the night and plan safe actions.", planes: withOffice, wave_percent: 10 }]);
  const rollouts = page.getByRole("region", { name: "Rollouts" });
  await expect(rollouts.locator(".campus-rollout")).toHaveCount(2);
  await expect(rollouts.locator(".campus-rollout").first()).toContainText("running");
  await shot(page, testInfo, "bulk-rollout", ".campus-rollouts");
  await rollouts.getByRole("button", { name: "Pause" }).click();
  await expect(rollouts.locator(".campus-rollout").first()).toContainText("operator pause");
  expect(calls.at(-1)).toEqual(["/api/v1/campus/rollouts/rollout-1/pause", null]);
  await rollouts.getByRole("button", { name: "Resume" }).click();
  await expect(rollouts.getByRole("button", { name: "Pause" })).toBeVisible();

  // A filter result in waves of 25%.
  await page.goto("/campus/districts/DemoApp%20AI?q=needs");
  const needs = campus.planes.filter((plane) => plane.district === "DemoApp AI" && plane.office && plane.needs > 0).map((plane) => plane.name);
  await target.selectOption("filter");
  await desk.getByLabel("Waves of").selectOption("25");
  await desk.getByLabel("Goal text").fill("Answer the open questions.");
  calls.length = 0;
  await desk.getByRole("button", { name: `Give goal to ${needs.length}` }).click();
  // Wait for the request: the click returns before the browser sends it.
  const rollout = () => calls.find(([path]) => path === "/api/v1/campus/rollouts");
  await expect.poll(rollout).toBeTruthy();
  // The desk keeps the order of the filter result; the set of planes is what counts.
  const [, sent] = rollout();
  expect({ ...sent, planes: [...sent.planes].sort() }).toEqual({ text: "Answer the open questions.", planes: [...needs].sort(), wave_percent: 25 });
  await shot(page, testInfo, "bulk-filter-desk", ".campus-order-desk");
  expect(await seriousViolations(page)).toEqual([]);
});

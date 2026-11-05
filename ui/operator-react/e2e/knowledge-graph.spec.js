import { expect, test } from "@playwright/test";
import axe from "axe-core";

const nodes = Array.from({ length: 18 }, (_, index) => ({
  id: `n${index}`,
  block_id: `n${index}`,
  knowledge_id: `knowledge.${index}`,
  title: index === 0 ? "Shared platform" : `Record ${index}`,
  type: ["note", "source", "claim"][index % 3],
  tags: [index % 2 ? "naim" : "architecture"],
  degree: index === 0 ? 17 : 1,
  degree_complete: true,
  version_state: "head",
}));
const graph = {
  nodes,
  edges: nodes.slice(1).map((node) => ({
    relation_id: `r${node.id}`,
    from_block_id: "n0",
    to_block_id: node.id,
    type: node.id === "n1" ? "index_entry" : "depends_on",
    origin: node.id === "n1" ? "index_payload" : "canonical",
    directed: true,
  })),
  snapshot_id: "fixture:1",
  vault_id: "fixture",
  partial: false,
  index_links: { state: "ready", generation: "fixture-index" },
};
async function fixtures(page) {
  await page.route("**/api/v1/**", (route) => {
    const path = new URL(route.request().url()).pathname;
    let payload = { items: [], nodes: [], groups: [], skills: [] };
    if (path.endsWith("/auth/state"))
      payload = {
        authenticated: true,
        setup_required: false,
        user: { username: "graph-test", role: "admin" },
      };
    if (path.endsWith("/dashboard"))
      payload = {
        plane: { total: 0 },
        runtime: { ready_nodes: 0 },
        rollout: { total_actions: 0 },
        alerts: { total: 0 },
      };
    if (path.endsWith("/graph-overview")) payload = graph;
    if (path.endsWith("/graph-neighborhood"))
      payload = {
        ...graph,
        nodes: [
          ...nodes,
          {
            id: "expanded",
            block_id: "expanded",
            knowledge_id: "expanded",
            title: "Expanded neighbor",
            type: "note",
            degree: 1,
            degree_complete: true,
          },
        ],
        edges: [
          ...graph.edges,
          {
            relation_id: "new",
            from_block_id: "n0",
            to_block_id: "expanded",
            type: "related",
          },
        ],
      };
    if (path.includes("/blocks/"))
      payload = {
        block: { body: "Source evidence for the selected knowledge record." },
      };
    if (path.endsWith("/live/stream"))
      return route.fulfill({
        status: 200,
        contentType: "text/event-stream",
        body: "",
      });
    return route.fulfill({
      status: 200,
      contentType: "application/json",
      body: JSON.stringify(payload),
    });
  });
}
test("knowledge graph supports search, keyboard selection, expansion and category colors", async ({
  page,
}) => {
  const errors = [];
  page.on("pageerror", (error) => errors.push(error.message));
  await fixtures(page);
  await page.goto("/?page=knowledge-vault");
  await expect(page.locator(".knowledge-graph-status")).toContainText(
    "18 records",
  );
  await expect(page.locator(".knowledge-vault-overview-grid")).toContainText("16 canonical · 1 index links");
  await expect(page.locator(".knowledge-graph-status")).toContainText("Link index: ready");
  await expect(
    page
      .locator(".knowledge-graph-canvas canvas")
      .or(page.getByTestId("knowledge-graph-fallback")),
  ).toBeVisible();
  await page.locator(".knowledge-graph-list summary").click();
  const record = page
    .locator(".knowledge-graph-list button")
    .filter({ hasText: "Shared platform" });
  await record.focus();
  await page.keyboard.press("Enter");
  await expect(
    page.getByRole("complementary", { name: "Selected record" }),
  ).toContainText("17 relations");
  await page.getByRole("button", { name: "Expand neighbors" }).click();
  await expect(page.locator(".knowledge-graph-status")).toContainText(
    "19 records",
  );
  await page.getByLabel("Color by").selectOption("tag");
  await expect(page.locator(".knowledge-graph-legend")).toContainText(
    "tag:naim",
  );
  await page.getByLabel("Find records").fill("Expanded neighbor");
  await expect(page.locator(".knowledge-graph-status")).toContainText(
    "1 records",
  );
  await page.getByLabel("Find records").fill("");
  await page.getByRole("button", { name: "Close details" }).click();
  if (await page.locator(".knowledge-graph-canvas canvas").count())
    await page.getByRole("button", { name: "Fit graph" }).click();
  else
    await expect(
      page.getByRole("button", { name: "Fit graph" }),
    ).toBeDisabled();
  await page.screenshot({
    path: test.info().outputPath("knowledge-graph.png"),
    fullPage: true,
  });
  await page.evaluate(axe.source);
  const violations = await page.evaluate(
    async () =>
      (
        await window.axe.run(document.querySelector(".knowledge-graph"), {
          runOnly: ["wcag2a", "wcag2aa"],
        })
      ).violations,
  );
  expect(violations).toEqual([]);
  expect(errors).toEqual([]);
});
test("knowledge graph respects reduced motion and survives empty search", async ({
  page,
}) => {
  await page.emulateMedia({ reducedMotion: "reduce" });
  await fixtures(page);
  await page.goto("/?page=knowledge-vault");
  await expect(page.getByLabel("Animate layout")).not.toBeChecked();
  await page.getByLabel("Find records").fill("no matching record");
  await expect(page.locator(".knowledge-graph-empty")).toContainText(
    "Clear the search",
  );
});

test("observed retrieval supports pause, request selection, replay, and trace gaps", async ({
  page,
}) => {
  await fixtures(page);
  const time = Date.now();
  const observed = [
    { type: "retrieval.started" },
    { type: "node.read", block_id: "n0" },
    {
      type: "edge.traversed",
      relation_id: "rn1",
      from_block_id: "n0",
      to_block_id: "n1",
    },
    { type: "context.included", block_id: "n1" },
    { type: "retrieval.completed" },
  ].map((event, index) => ({
    ...event,
    event_id: `trace:${index + 1}`,
    sequence: index + 1,
    stream_id: "trace",
    request_id: "model-request-test",
    origin: "model_retrieval",
    occurred_at_ms: time + index * 30,
  }));
  await page.route("**/api/v1/knowledge-vault/graph-activity", (route) => {
    const since = route.request().postDataJSON().since_sequence || 0;
    return route.fulfill({
      status: 200,
      contentType: "application/json",
      body: JSON.stringify({
        stream_id: "trace",
        next_sequence: 5,
        events: observed.filter((event) => event.sequence > since),
        gap: true,
      }),
    });
  });
  await page.goto("/?page=knowledge-vault");
  const activity = page.getByRole("region", { name: "Retrieval activity" });
  await expect(activity).toContainText("5 retained events");
  await expect(activity).toContainText("Some activity is missing");
  await activity.getByRole("button", { name: "Pause activity" }).click();
  await expect(activity).toContainText("Paused");
  await activity
    .getByLabel("Request", { exact: true })
    .selectOption("model-request-test");
  await activity.getByRole("button", { name: "Replay request" }).click();
  await expect(activity).toContainText("Replay");
  if (await page.locator(".knowledge-graph-canvas canvas").count()) {
    await expect
      .poll(async () =>
        Number(
          await page
            .locator(".knowledge-graph-canvas canvas")
            .getAttribute("data-active-pulses"),
        ),
      )
      .toBeGreaterThan(0);
  } else {
    await expect(page.getByTestId("knowledge-graph-fallback")).toContainText(
      "record list",
    );
    await activity.getByText("Read activity records").click();
    await expect(activity.locator("li")).toHaveCount(5);
  }
  await activity.getByRole("button", { name: "Stop replay" }).click();
  await activity.getByRole("button", { name: "Resume activity" }).click();
  await expect(activity.locator(".knowledge-graph-activity-state")).toHaveText(
    "Live",
  );
  expect(
    await page.evaluate(
      () => document.documentElement.scrollWidth <= innerWidth,
    ),
  ).toBe(true);
});

test("knowledge graph keeps search and details available without WebGL", async ({
  page,
}) => {
  const errors = [];
  page.on("pageerror", (error) => errors.push(error.message));
  page.on("console", (message) => {
    if (message.type() === "error") errors.push(message.text());
  });
  await page.addInitScript(() => {
    const getContext = HTMLCanvasElement.prototype.getContext;
    HTMLCanvasElement.prototype.getContext = function (type, ...args) {
      return ["webgl", "webgl2"].includes(type)
        ? null
        : getContext.call(this, type, ...args);
    };
  });
  await fixtures(page);
  await page.goto("/?page=knowledge-vault");
  await expect(page.getByTestId("knowledge-graph-fallback")).toContainText(
    "record list",
  );
  await expect(page.getByRole("button", { name: "Fit graph" })).toBeDisabled();
  await expect(page.getByRole("button", { name: "Zoom in" })).toBeDisabled();
  await page.getByLabel("Find records").fill("Shared platform");
  await page.locator(".knowledge-graph-list summary").click();
  await page.locator(".knowledge-graph-list button").click();
  await expect(
    page.getByRole("complementary", { name: "Selected record" }),
  ).toContainText("Source evidence");
  await expect(
    page.getByRole("button", { name: "Focus record" }),
  ).toBeDisabled();
  await page.getByLabel("Find records").fill("no matching record");
  await expect(page.locator(".knowledge-graph-empty")).toContainText(
    "Clear the search",
  );
  await expect(page.getByTestId("knowledge-graph-fallback")).toBeVisible();
  expect(errors).toEqual([]);
});

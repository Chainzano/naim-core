import { expect, test } from "@playwright/test";
import { installApiFixtures } from "./apiFixtures.js";

// Saves a review screenshot when NAIM_SKILLS_SCREENSHOTS names a folder.
async function capture(page, name) {
  if (!process.env.NAIM_SKILLS_SCREENSHOTS) return;
  const { mkdir } = await import("node:fs/promises");
  await mkdir(process.env.NAIM_SKILLS_SCREENSHOTS, { recursive: true });
  const fullPage = !(await page.locator("dialog[open]").count());
  if (fullPage) await page.evaluate(() => window.scrollTo(0, 0));
  await page.screenshot({ path: `${process.env.NAIM_SKILLS_SCREENSHOTS}/${name}.png`, fullPage });
}

const base64 = (text) => Buffer.from(text, "utf8").toString("base64");

const packageFiles = {
  "skill.py": [
    "from table_read import TableReadSkill",
    "",
    "",
    "class CsvReportSkill(TableReadSkill):",
    "    def run(self, ctx, args):",
    "        table = self.read_table(ctx, args[\"grantId\"], args[\"path\"])",
    "        rows = [row for row in table[\"rows\"] if row.get(\"amount\")]",
    "        total = sum(float(row[\"amount\"]) for row in rows)",
    "        return {\"total\": total, \"examples\": rows[:2], \"source\": table[\"source\"]}",
    "",
  ].join("\n"),
  "tests/test_skill.py": [
    "from naim_skill.testing import SkillTestCase",
    "",
    "",
    "class CsvReportTest(SkillTestCase):",
    "    def test_total(self):",
    "        result = self.call({\"grantId\": \"g-1\", \"path\": \"sales.csv\"})",
    "        self.assertEqual(result.data[\"total\"], 6.5)",
    "",
    "    def test_empty(self):",
    "        result = self.call({\"grantId\": \"g-1\", \"path\": \"empty.csv\"})",
    "        self.assertEqual(result.data[\"total\"], 0)",
    "",
  ].join("\n"),
  "tests/data/sales.csv": "region,amount\nnorth,2.5\nsouth,4\n",
};

const sha = (seed) => `${seed}${"0123456789abcdef".repeat(4)}`.slice(0, 64);

function programVersion(version, review, extra = {}) {
  return {
    skillId: "csv-report",
    version,
    kind: "program",
    usage: [
      "## When to use",
      "The user asks for totals of a CSV table.",
      "## Arguments",
      "`grantId`, `path` of the table.",
      "## Result",
      "`total`, two `examples` and the `source`.",
      "## Limits",
      "Tables up to 50 MB.",
    ].join("\n"),
    extends: { skillId: "table-read", version: 2 },
    entrypoint: "skill:CsvReportSkill",
    runtime: { python: "3.13", libraries: "naim-skill-libs-2026.11" },
    inputSchema: {
      type: "object",
      required: ["grantId", "path"],
      properties: { grantId: { type: "string" }, path: { type: "string" } },
    },
    outputSchema: {
      type: "object",
      required: ["total", "examples", "source"],
      properties: { total: { type: "number" }, examples: { type: "array" }, source: { type: "string" } },
    },
    effects: ["read"],
    limits: { timeout_ms: 30000, memory_mb: 512, output_kb: 256, ctx_calls: 50 },
    package: {
      files: Object.entries(packageFiles).map(([path, text], index) => ({
        path,
        size: Buffer.byteLength(text),
        sha256: sha(`f${index}`),
      })),
      sha256: sha(`p${version}`),
    },
    tests: { passed: true, total: 6, failed: 0, skipped: 0, report: "Ran 6 tests in 0.84s\n\nOK", runAt: "2026-11-26T09:40:00Z" },
    author: { model: "inkling-2-mini", session: "sess-7f2a", createdIn: "background" },
    review,
    createdAt: `2026-11-2${version}T09:30:00Z`,
    reviewedAt: review.status === "draft" ? "" : `2026-11-2${version}T09:41:00Z`,
    ...extra,
  };
}

function buildState() {
  const skills = [
    { id: "csv-report", name: "CSV report", group_path: "data/tables", internal: false, current_version: 3, blocked_reason: "", kind: "program", usage_summary: "The user asks for totals of a CSV table.", review_status: "approved", plane_names: ["maglev", "demoapp-assistant"], created_at: "2026-11-21T09:30:00Z", updated_at: "2026-11-26T09:41:00Z" },
    { id: "table-read", name: "Table read", group_path: "data/tables", internal: true, current_version: 2, blocked_reason: "", kind: "program", usage_summary: "Read a table from a granted file.", review_status: "approved", plane_names: ["maglev"] },
    { id: "pdf-word-count", name: "PDF word count", group_path: "documents", internal: false, current_version: 1, blocked_reason: "parent table-read v2 was revoked; tests on v1 failed", kind: "program", usage_summary: "Count words in a PDF on the device.", review_status: "approved", plane_names: ["demoapp-assistant"] },
    { id: "answer-style", name: "Answer style", group_path: "code-agent", internal: true, current_version: 1, blocked_reason: "", kind: "instructions", usage_summary: "Answer in short sentences.", review_status: "approved", plane_names: ["maglev"] },
    { id: "market-overview", name: "Market overview", group_path: "lt-demoapp/market", internal: false, current_version: 0, blocked_reason: "", kind: "", usage_summary: "", review_status: "", plane_names: [] },
  ];
  const versions = {
    "csv-report": [
      programVersion(1, { status: "revoked", checks: ["syntax", "imports", "effects", "hierarchy", "tests"], reason: "wrong total for an empty file", problems: [] }),
      programVersion(2, { status: "approved", checks: ["syntax", "imports", "effects", "hierarchy", "tests"], reason: "", problems: [] }),
      programVersion(3, { status: "approved", checks: ["syntax", "imports", "effects", "hierarchy", "tests"], reason: "", problems: [] }),
      programVersion(
        4,
        { status: "draft", checks: [], reason: "", problems: [] },
        { tests: {}, author: { model: "inkling-2-mini", session: "sess-9c41", createdIn: "session" }, effects: ["read", "network"] },
      ),
    ],
    "answer-style": [
      {
        skillId: "answer-style",
        version: 1,
        kind: "instructions",
        usage: "Answer in short sentences. Put the result first.",
        author: { createdIn: "migration" },
        review: { status: "approved", checks: ["migrated"], reason: "", problems: [] },
        createdAt: "2026-11-26T08:00:00Z",
        reviewedAt: "2026-11-26T08:00:00Z",
      },
    ],
    "market-overview": [],
  };
  const planeSkills = {
    maglev: [
      { id: "csv-report", enabled: true, session_ids: ["sess-7f2a"], naim_links: [], allowed_effects: ["read"] },
      { id: "answer-style", enabled: false, session_ids: [], naim_links: ["naim://maglev/style"], allowed_effects: ["read"] },
    ],
  };
  return { skills, versions, planeSkills, requests: [] };
}

function versionSummary(version) {
  const { usage, inputSchema, outputSchema, package: _package, tests, ...summary } = version;
  return summary;
}

async function mockSkillsApi(page, state) {
  await installApiFixtures(page);
  await page.route("**/api/v1/**", async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const path = url.pathname;
    const method = request.method();
    const json = (payload, status = 200) =>
      route.fulfill({ status, contentType: "application/json", body: JSON.stringify(payload) });
    const body = request.postData() ? request.postDataJSON() : null;
    if (method !== "GET") state.requests.push({ method, path, body });

    if (path === "/api/v1/planes") {
      return json({ items: [{ name: "maglev", state: "running", desired_state_v2: { skills: { enabled: true } } }] });
    }
    if (path === "/api/v1/skills-factory" && method === "GET") {
      return json({ skills: state.skills, groups: [{ path: "data/tables" }, { path: "documents" }] });
    }
    if (path === "/api/v1/skills-factory" && method === "POST") {
      const skill = { id: body.id || "new-skill", name: body.name, group_path: body.group_path, internal: body.internal, current_version: 0, blocked_reason: "", plane_names: [] };
      state.skills.push(skill);
      state.versions[skill.id] = [];
      return json(skill);
    }
    const planeMatch = path.match(/^\/api\/v1\/planes\/([^/]+)\/skills(?:\/([^/]+))?(?:\/(attach))?$/);
    if (planeMatch) {
      const [, plane, skillId, action] = planeMatch;
      const bindings = state.planeSkills[plane] || (state.planeSkills[plane] = []);
      if (action === "attach") bindings.push({ id: skillId, enabled: true, session_ids: [], naim_links: [], allowed_effects: ["read"] });
      if (skillId && method === "PATCH") Object.assign(bindings.find((item) => item.id === skillId), body);
      if (skillId && method === "DELETE") bindings.splice(bindings.findIndex((item) => item.id === skillId), 1);
      return json({
        skills: bindings.map((binding) => {
          const skill = state.skills.find((item) => item.id === binding.id);
          const current = (state.versions[binding.id] || []).find((item) => item.version === skill.current_version);
          return { ...skill, ...binding, current: current ? versionSummary(current) : null, updated_at: "2026-11-26T09:41:00Z" };
        }),
      });
    }
    const match = path.match(/^\/api\/v1\/skills-factory\/([^/]+)(?:\/versions(?:\/(\d+)(?:\/(approve|revoke|package))?)?)?$/);
    if (match && !["groups"].includes(match[1])) {
      const [, skillId, versionText, action] = match;
      const skill = state.skills.find((item) => item.id === skillId);
      const versions = state.versions[skillId] || [];
      if (!skill) return json({ status: "not_found", message: `skill '${skillId}' not found` }, 404);
      if (!versionText && path.endsWith("/versions") && method === "POST") {
        const created = {
          skillId,
          version: versions.length + 1,
          kind: body.kind,
          usage: body.usage,
          author: { ...body.author, model: "", session: "" },
          review: { status: "draft", checks: [], reason: "", problems: [] },
          createdAt: "2026-11-26T10:00:00Z",
          reviewedAt: "",
        };
        versions.push(created);
        return json(created);
      }
      if (!versionText) {
        if (method === "PATCH") Object.assign(skill, body);
        return json({ ...skill, versions: versions.map(versionSummary) });
      }
      const version = versions.find((item) => item.version === Number(versionText));
      if (action === "package") {
        return json({
          sha256: version.package.sha256,
          files: Object.entries(packageFiles).map(([filePath, text]) => ({ path: filePath, contentBase64: base64(text) })),
        });
      }
      if (action === "approve") {
        if (version.kind === "program") {
          version.review = {
            status: "rejected",
            checks: ["syntax", "imports", "hierarchy"],
            reason: "static checks and tests failed",
            problems: [
              { check: "effects", path: "skill.py", line: 14, message: "network effect is wider than the parent table-read v2 (read)" },
              { check: "imports", path: "skill.py", line: 2, message: "module 'requests' is not in naim-skill-libs-2026.11" },
            ],
          };
          version.tests = {
            passed: false, total: 7, failed: 2, skipped: 1, error: "", violation: "",
            report: "FAIL: test_empty (tests.test_skill.CsvReportTest)\nAssertionError: 0.0 != 0\n\nFAIL: test_remote (tests.test_skill.CsvReportTest)\nundeclared effect: network\n\nRan 7 tests in 1.12s\n\nFAILED (failures=2, skipped=1)",
            runAt: "2026-11-26T10:05:00Z",
          };
        } else {
          version.review = { status: "approved", checks: ["usage"], reason: "", problems: [] };
          skill.current_version = version.version;
        }
        version.reviewedAt = "2026-11-26T10:05:00Z";
        return json(version);
      }
      if (action === "revoke") {
        version.review = { ...version.review, status: "revoked", reason: body.reason };
        skill.current_version = 2;
        return json(version);
      }
      return json(version);
    }
    return route.fallback();
  });
}

// NAIM_SKILLS_REVIEW_WIDTH sets one viewport width for review screenshots.
const reviewWidth = Number(process.env.NAIM_SKILLS_REVIEW_WIDTH || 0);

test.describe("Skills Factory v2", () => {
  test.skip(({ browserName }) => browserName !== "chromium", "One engine covers the mocked API flows.");
  if (reviewWidth > 0) {
    test.use({ viewport: { width: reviewWidth, height: reviewWidth < 600 ? 844 : 1000 } });
  }

  test("catalog shows versions, kinds and blocked skills", async ({ page }, testInfo) => {
    const state = buildState();
    await mockSkillsApi(page, state);
    await page.goto("/skills");
    await expect(page.getByRole("heading", { name: "Global skill catalog" })).toBeVisible();
    const blocked = page.locator(".list-card").filter({ hasText: "PDF word count" });
    await expect(blocked.getByText("Blocked: parent table-read v2 was revoked; tests on v1 failed")).toBeVisible();
    await expect(page.locator(".list-card").filter({ hasText: "Market overview" }).getByText("no approved version")).toBeVisible();
    await expect(page.locator(".list-card").filter({ hasText: "CSV report" }).getByText("v3", { exact: true })).toBeVisible();
    const width = page.viewportSize().width;
    await capture(page, `${testInfo.project.name}-${width}-skills-list`);
    if (process.env.NAIM_SKILLS_SCREENSHOTS) {
      await blocked.scrollIntoViewIfNeeded();
      await page.screenshot({ path: `${process.env.NAIM_SKILLS_SCREENSHOTS}/${testInfo.project.name}-${width}-skills-list-blocked.png` });
    }
  });

  test("program version: history, package file, rejected approve, revoke", async ({ page }, testInfo) => {
    const state = buildState();
    await mockSkillsApi(page, state);
    const width = page.viewportSize().width;
    await page.goto("/skills");
    await page.getByRole("link", { name: "Open skill CSV report" }).click();
    await expect(page.getByRole("heading", { name: "CSV report" })).toBeVisible();
    const history = page.locator(".skill-version-table");
    await expect(history.locator("tr").filter({ hasText: "v3" }).getByText("current")).toBeVisible();
    await expect(history.getByText("wrong total for an empty file")).toBeVisible();
    await expect(page.getByText("Program versions are created by models through the API.")).toBeVisible();
    await expect(page.getByRole("button", { name: "Create draft version" })).toHaveCount(0);
    await capture(page, `${testInfo.project.name}-${width}-skill-detail`);

    await history.getByRole("link", { name: "v3" }).click();
    await expect(page.getByRole("heading", { name: "Version 3" })).toBeVisible();
    await page.getByRole("button", { name: "Show file skill.py" }).click();
    await expect(page.getByLabel("skill.py", { exact: true })).toContainText("class CsvReportSkill(TableReadSkill)");
    await page.getByText("Test report", { exact: true }).click();
    await expect(page.getByText("Ran 6 tests in 0.84s")).toBeVisible();
    await capture(page, `${testInfo.project.name}-${width}-program-version`);

    await page.getByRole("button", { name: "Revoke" }).click();
    const revokeDialog = page.getByRole("dialog", { name: "Revoke version 3" });
    await expect(revokeDialog).toBeVisible();
    await expect(revokeDialog.getByRole("button", { name: "Revoke" })).toBeDisabled();
    await revokeDialog.getByLabel("Reason (required)").fill("wrong totals for refunds");
    await capture(page, `${testInfo.project.name}-${width}-revoke-dialog`);
    await revokeDialog.getByRole("button", { name: "Revoke" }).click();
    await expect(page.locator(".skill-version-panel").getByText("Revoke reason: wrong totals for refunds")).toBeVisible();
    expect(state.requests).toContainEqual({
      method: "POST",
      path: "/api/v1/skills-factory/csv-report/versions/3/revoke",
      body: { reason: "wrong totals for refunds" },
    });

    await history.getByRole("link", { name: "v4" }).click();
    await expect(page.getByRole("heading", { name: "Version 4" })).toBeVisible();
    await page.getByRole("button", { name: "Approve" }).click();
    const approveDialog = page.getByRole("dialog", { name: "Approve version 4" });
    await expect(approveDialog).toContainText("static checks and the tests of the skill chain");
    await approveDialog.getByRole("button", { name: "Approve" }).click();
    await expect(page.getByRole("alert").filter({ hasText: "Version 4 was rejected" })).toBeVisible();
    await expect(page.getByText("network effect is wider than the parent table-read v2 (read)")).toBeVisible();
    await expect(page.getByText("skill.py:14")).toBeVisible();
    await page.getByText("Test report", { exact: true }).click();
    await expect(page.getByText("FAILED (failures=2, skipped=1)")).toBeVisible();
    await page.locator(".skill-version-panel").scrollIntoViewIfNeeded();
    await capture(page, `${testInfo.project.name}-${width}-approve-rejected`);
  });

  test("create a skill and an instructions version", async ({ page }, testInfo) => {
    const state = buildState();
    await mockSkillsApi(page, state);
    await page.goto("/skills");
    const createForm = page.locator("section[aria-labelledby='skill-create-title']");
    await createForm.getByLabel("Name").fill("Refund policy");
    await createForm.getByLabel("Id (optional)").fill("Refund_Policy");
    await createForm.getByRole("button", { name: "Create skill" }).click();
    await expect(createForm.getByRole("alert")).toContainText("Id must start with a lowercase letter");
    await createForm.getByLabel("Id (optional)").fill("refund-policy");
    await createForm.getByLabel("Group path").fill("lt-demoapp/support");
    await createForm.getByRole("button", { name: "Create skill" }).click();
    await expect(page.getByRole("heading", { name: "Refund policy" })).toBeVisible();
    expect(state.requests).toContainEqual({
      method: "POST",
      path: "/api/v1/skills-factory",
      body: { id: "refund-policy", name: "Refund policy", group_path: "lt-demoapp/support", internal: false },
    });

    await expect(page.getByRole("heading", { name: "New instructions version" })).toBeVisible();
    const width = page.viewportSize().width;
    await expect(page.getByLabel("Match terms")).toHaveCount(0);
    await page.getByLabel("Usage (Markdown)").fill("Explain the refund rules in two sentences.");
    await page.getByRole("heading", { name: "New instructions version" }).scrollIntoViewIfNeeded();
    await capture(page, `${testInfo.project.name}-${width}-instructions-form`);
    await page.getByRole("button", { name: "Create draft version" }).click();
    await expect(page.getByRole("heading", { name: "Version 1" })).toBeVisible();
    await page.getByRole("button", { name: "Approve" }).click();
    await page.getByRole("dialog", { name: "Approve version 1" }).getByRole("button", { name: "Approve" }).click();
    await expect(page.getByText("Version 1 passed the review and is the current version.")).toBeVisible();
    await page.locator(".skill-version-panel").scrollIntoViewIfNeeded();
    await capture(page, `${testInfo.project.name}-${width}-instructions-version`);
    await expect(page.getByRole("heading", { name: "New instructions version" })).toBeVisible();
    expect(state.requests).toContainEqual({
      method: "POST",
      path: "/api/v1/skills-factory/refund-policy/versions",
      body: { kind: "instructions", usage: "Explain the refund rules in two sentences.", author: { createdIn: "operator" } },
    });
  });

  test("plane skills: attach, edit binding, detach", async ({ page }, testInfo) => {
    const state = buildState();
    await mockSkillsApi(page, state);
    await page.goto("/skills?view=plane&plane=maglev");
    await expect(page.getByRole("heading", { name: "maglev" })).toBeVisible();
    const attached = page.locator(".plane-skills-panel .list-card");
    await expect(attached).toHaveCount(2);
    await page.getByLabel("Skills Factory skill").selectOption("table-read");
    await page.getByRole("button", { name: "Attach", exact: true }).click();
    await expect(attached).toHaveCount(3);
    await attached.filter({ hasText: "Answer style" }).getByRole("button", { name: "Edit binding" }).click();
    await page.getByLabel("Session ids").fill("sess-1\nsess-2");
    const width = page.viewportSize().width;
    await capture(page, `${testInfo.project.name}-${width}-plane-skills`);
    await page.getByRole("button", { name: "Save binding" }).click();
    expect(state.requests).toContainEqual({
      method: "PATCH",
      path: "/api/v1/planes/maglev/skills/answer-style",
      body: { enabled: false, session_ids: ["sess-1", "sess-2"], naim_links: ["naim://maglev/style"], allowed_effects: ["read"] },
    });
    await attached.filter({ hasText: "Table read" }).getByRole("button", { name: "Detach" }).click();
    await page.getByRole("dialog", { name: "Detach skill" }).getByRole("button", { name: "Detach" }).click();
    await expect(attached).toHaveCount(2);
    expect(state.requests).toContainEqual({ method: "POST", path: "/api/v1/planes/maglev/skills/table-read/attach", body: null });
  });

  test("plane skills: allowed program effects of a binding", async ({ page }, testInfo) => {
    const state = buildState();
    await mockSkillsApi(page, state);
    await page.goto("/skills?view=plane&plane=maglev");
    const attached = page.locator(".plane-skills-panel .list-card");
    const csv = attached.filter({ hasText: "CSV report" });
    await expect(csv.getByText("Effects: read", { exact: true })).toBeVisible();
    await expect(attached.filter({ hasText: "Answer style" }).getByText(/^Effects:/)).toHaveCount(0);
    const width = page.viewportSize().width;
    await capture(page, `${testInfo.project.name}-${width}-plane-effects-list`);

    await attached.filter({ hasText: "Answer style" }).getByRole("button", { name: "Edit binding" }).click();
    await expect(page.getByRole("group", { name: "Allowed program effects" })).toHaveCount(0);
    await page.getByRole("button", { name: "Cancel" }).click();

    await csv.getByRole("button", { name: "Edit binding" }).click();
    const effects = page.getByRole("group", { name: "Allowed program effects" });
    await expect(effects).toBeVisible();
    await expect(effects.getByRole("checkbox", { name: /^Read/ })).toBeChecked();
    await expect(effects.getByRole("checkbox", { name: /^Network/ })).not.toBeChecked();
    await effects.getByRole("checkbox", { name: /^Network/ }).check();
    await effects.scrollIntoViewIfNeeded();
    await capture(page, `${testInfo.project.name}-${width}-plane-effects-edit`);
    await page.getByRole("button", { name: "Save binding" }).click();
    expect(state.requests).toContainEqual({
      method: "PATCH",
      path: "/api/v1/planes/maglev/skills/csv-report",
      body: { enabled: true, session_ids: ["sess-7f2a"], naim_links: [], allowed_effects: ["read", "network"] },
    });
    await expect(csv.getByText("Effects: read, network", { exact: true })).toBeVisible();
    await capture(page, `${testInfo.project.name}-${width}-plane-effects-saved`);
  });

  test("plane editor attaches skills from the catalog", async ({ page }, testInfo) => {
    const state = buildState();
    await mockSkillsApi(page, state);
    await page.goto("/planes/new");
    await expect(page.getByRole("heading", { name: "New plane", exact: true })).toBeVisible();
    await page.getByRole("navigation", { name: "Plane editor steps" }).getByRole("button", { name: "Features", exact: true }).click();
    await page.getByRole("button", { name: /^Skills Enable a dedicated plane-scoped Skills service/ }).click();
    await page.getByText("Skills sources", { exact: true }).click();
    const table = page.locator(".factory-skill-table").filter({ hasText: "CSV report" });
    await expect(table.locator("tr").filter({ hasText: "PDF word count" }).getByText("blocked")).toBeVisible();
    await expect(table.locator("tr").filter({ hasText: "Market overview" }).getByText("no approved version")).toBeVisible();
    await page.getByRole("checkbox", { name: "Attach csv-report", exact: true }).check();
    await table.scrollIntoViewIfNeeded();
    const width = page.viewportSize().width;
    if (process.env.NAIM_SKILLS_SCREENSHOTS) {
      await page.locator(".plane-editor-page").screenshot({
        path: `${process.env.NAIM_SKILLS_SCREENSHOTS}/${testInfo.project.name}-${width}-plane-editor-skills.png`,
      }).catch(() => capture(page, `${testInfo.project.name}-${width}-plane-editor-skills`));
    }
  });
});

import { describe, expect, it } from "vitest";

import { buildHostNodeOptions, chooseDefaultPlaneNode } from "./planeEditor/formHelpers.js";
import {
  acceptsInstructionsVersion,
  buildCreateFactorySkillPayload,
  buildFactorySkillMetadataPayload,
  buildInstructionsVersionPayload,
  buildSkillsFactoryGroupTree,
  collectGroupSkillIds,
  decodeSkillPackageFile,
  filterPlaneSelectableSkills,
  filterSkillsFactoryItems,
  formatSkillGroupPath,
  formatSkillVersion,
  NO_GROUP_TREE_PATH,
  normalizeSkillVersion,
  parseSkillDetail,
  reviewedSkillVersion,
  reviewStatusClass,
  skillAvailability,
  skillKind,
  sortSkillsFactoryItems,
  summarizeSkillTests,
} from "./skillsFactory.js";
import { formatPlaneDashboardSkillsSummary } from "./planeSkills.js";

describe("skillsFactory utils", () => {
  const items = [
    {
      id: "skill-zeta",
      name: "Zeta",
      group_path: "code-agent/debugging",
      kind: "instructions",
      usage_summary: "Always answer BLUE",
      review_status: "approved",
      current_version: 2,
      blocked_reason: "",
      plane_names: ["maglev"],
    },
    {
      id: "skill-alpha",
      name: "Alpha",
      group_path: "code-agent",
      kind: "program",
      usage_summary: "Count words in a PDF",
      review_status: "approved",
      current_version: 1,
      blocked_reason: "parent table-read v2 is revoked",
      plane_names: ["maglev", "demo", "prod"],
    },
  ];

  it("sorts by plane count before name", () => {
    expect(sortSkillsFactoryItems(items, "plane_count").map((item) => item.id)).toEqual([
      "skill-alpha",
      "skill-zeta",
    ]);
  });

  it("filters across id, usage summary, kind, blocked reason, and plane usage", () => {
    expect(filterSkillsFactoryItems(items, "blue").map((item) => item.id)).toEqual([
      "skill-zeta",
    ]);
    expect(filterSkillsFactoryItems(items, "program").map((item) => item.id)).toEqual([
      "skill-alpha",
    ]);
    expect(filterSkillsFactoryItems(items, "revoked").map((item) => item.id)).toEqual([
      "skill-alpha",
    ]);
    expect(filterPlaneSelectableSkills(items, "prod").map((item) => item.id)).toEqual([
      "skill-alpha",
    ]);
  });

  it("builds a group tree and filters by subtree", () => {
    const tree = buildSkillsFactoryGroupTree(items, [{ path: "lt-demoapp/demoexchange/account" }]);
    expect(tree.total_skill_count).toBe(2);
    expect(tree.children.map((item) => item.path)).toEqual(["code-agent", "lt-demoapp"]);
    expect(tree.children[0].children.map((item) => item.path)).toEqual(["code-agent/debugging"]);
    expect(filterSkillsFactoryItems(items, "", "code-agent").map((item) => item.id)).toEqual([
      "skill-zeta",
      "skill-alpha",
    ]);
    expect(
      filterSkillsFactoryItems(items, "", "code-agent/debugging").map((item) => item.id),
    ).toEqual(["skill-zeta"]);
    expect(collectGroupSkillIds(items, "code-agent")).toEqual(["skill-zeta", "skill-alpha"]);
  });

  it("formats empty group paths as no group", () => {
    expect(formatSkillGroupPath("")).toBe("No group");
    expect(formatSkillGroupPath(" demoexchange / streams ")).toBe("demoexchange/streams");
  });

  it("adds No group node and filters ungrouped items", () => {
    const tree = buildSkillsFactoryGroupTree([
      ...items,
      {
        id: "skill-ungrouped",
        name: "Ungrouped",
        group_path: "",
        current_version: 0,
        plane_names: [],
      },
    ]);
    expect(tree.children.map((item) => item.path)).toEqual(["code-agent", NO_GROUP_TREE_PATH]);
    expect(filterSkillsFactoryItems(items, "", NO_GROUP_TREE_PATH)).toEqual([]);
    expect(
      filterSkillsFactoryItems(
        [
          ...items,
          {
            id: "skill-ungrouped",
            name: "Ungrouped",
            group_path: "",
            current_version: 0,
            plane_names: [],
          },
        ],
        "",
        NO_GROUP_TREE_PATH,
      ).map((item) => item.id),
    ).toEqual(["skill-ungrouped"]);
  });
});

describe("skillsFactory versions", () => {
  const programVersion = {
    skillId: "csv-report",
    version: 3,
    kind: "program",
    usage: "## When to use\nCount rows.",
    extends: { skillId: "table-read", version: 2 },
    entrypoint: "skill:CsvReportSkill",
    runtime: { python: "3.13", libraries: "naim-skill-libs-2026.11" },
    inputSchema: { type: "object" },
    outputSchema: { type: "object" },
    effects: ["read"],
    limits: { timeout_ms: 30000, memory_mb: 512, output_kb: 256, ctx_calls: 50 },
    package: { files: [{ path: "skill.py", sha256: "ab", size: 120 }], sha256: "cd" },
    tests: { passed: false, total: 4, failed: 1, skipped: 1, report: "FAIL: test_empty", runAt: "2026-11-26T10:00:00Z" },
    author: { model: "inkling-2-mini", session: "s-1", createdIn: "session" },
    review: {
      status: "rejected",
      checks: ["syntax", "imports"],
      reason: "tests failed",
      problems: [{ check: "effects", path: "skill.py", line: 12, message: "network is not declared" }],
    },
    createdAt: "2026-11-26T09:00:00Z",
    reviewedAt: "2026-11-26T10:00:00Z",
  };

  it("normalizes the version JSON of the controller", () => {
    const version = normalizeSkillVersion(programVersion);
    expect(version).toMatchObject({
      version: 3,
      kind: "program",
      extends: { skillId: "table-read", version: 2 },
      packageSha256: "cd",
      status: "rejected",
      reason: "tests failed",
      checks: ["syntax", "imports"],
    });
    expect(version.packageFiles).toHaveLength(1);
    expect(version.problems[0].line).toBe(12);
  });

  it("gives safe defaults for a version summary", () => {
    const version = normalizeSkillVersion({ version: 1, kind: "instructions", review: { status: "draft" } });
    expect(version).toMatchObject({ version: 1, status: "draft", extends: null, tests: null });
    expect(version).not.toHaveProperty("matchTerms");
    expect(version.packageFiles).toEqual([]);
    expect(normalizeSkillVersion(null).version).toBe(0);
  });

  it("summarizes the test report", () => {
    expect(summarizeSkillTests(normalizeSkillVersion(programVersion).tests)).toMatchObject({
      passed: false,
      total: 4,
      failed: 1,
      skipped: 1,
      succeeded: 2,
      report: "FAIL: test_empty",
    });
    expect(summarizeSkillTests(null)).toBeNull();
  });

  it("parses the skill detail with versions newest first", () => {
    const detail = parseSkillDetail({
      id: "csv-report",
      name: "CSV report",
      current_version: 2,
      plane_names: ["maglev"],
      versions: [
        { version: 1, kind: "program", review: { status: "approved" } },
        { version: 3, kind: "program", review: { status: "draft" } },
        { version: 2, kind: "program", review: { status: "approved" } },
      ],
    });
    expect(detail.skill.name).toBe("CSV report");
    expect(detail.versions.map((item) => item.version)).toEqual([3, 2, 1]);
    expect(detail.planeNames).toEqual(["maglev"]);
    expect(parseSkillDetail({ skill: { id: "a" }, planes: [{ plane_name: "demo" }] }).planeNames).toEqual(["demo"]);
  });

  it("takes the skill kind from the first version", () => {
    const program = parseSkillDetail({ id: "a", versions: [{ version: 1, kind: "program" }] });
    const instructions = parseSkillDetail({ id: "b", versions: [{ version: 1, kind: "instructions" }] });
    const empty = parseSkillDetail({ id: "c", versions: [] });
    expect(skillKind(program)).toBe("program");
    expect(skillKind(empty)).toBe("");
    expect(acceptsInstructionsVersion(program)).toBe(false);
    expect(acceptsInstructionsVersion(instructions)).toBe(true);
    expect(acceptsInstructionsVersion(empty)).toBe(true);
  });

  it("finds the reviewed version in an approve reply", () => {
    expect(reviewedSkillVersion(programVersion).status).toBe("rejected");
    expect(reviewedSkillVersion({ version: programVersion }).version).toBe(3);
    expect(reviewedSkillVersion({ status: "conflict", message: "busy" })).toBeNull();
  });

  it("shows availability and review status", () => {
    expect(skillAvailability({ current_version: 2 })).toMatchObject({ state: "available", label: "v2" });
    expect(skillAvailability({ current_version: 0 })).toMatchObject({ state: "unavailable", label: "no approved version" });
    expect(skillAvailability({ current_version: 2, blocked_reason: "parent revoked" }).state).toBe("blocked");
    expect(formatSkillVersion(0)).toBe("no approved version");
    expect(reviewStatusClass("approved")).toBe("is-healthy");
    expect(reviewStatusClass("rejected")).toBe("is-critical");
    expect(reviewStatusClass("revoked")).toBe("is-warning");
    expect(reviewStatusClass("draft")).toBe("");
  });

  it("decodes UTF-8 package files and marks binary files", () => {
    const text = "print('Привет')\n";
    const base64 = btoa(String.fromCharCode(...new TextEncoder().encode(text)));
    expect(decodeSkillPackageFile(base64)).toEqual({ text, binary: false });
    expect(decodeSkillPackageFile(btoa(String.fromCharCode(0xff, 0xfe, 0x00))).binary).toBe(true);
  });

  it("builds the create skill payload", () => {
    expect(buildCreateFactorySkillPayload({ name: " CSV report ", groupPath: "data/tables", internal: true })).toEqual({
      payload: { name: "CSV report", group_path: "data/tables", internal: true },
    });
    expect(buildCreateFactorySkillPayload({ id: "csv-report", name: "CSV" }).payload.id).toBe("csv-report");
    expect(buildCreateFactorySkillPayload({ id: "CSV_Report", name: "CSV" }).error).toMatch(/Id must start/);
    expect(buildCreateFactorySkillPayload({ name: " " }).error).toBe("Name is required.");
    expect(buildFactorySkillMetadataPayload({ name: "A", groupPath: " g ", internal: false })).toEqual({
      payload: { name: "A", group_path: "g", internal: false },
    });
  });

  it("builds the instructions version payload", () => {
    expect(
      buildInstructionsVersionPayload({ usage: " Answer in English. " }),
    ).toEqual({
      payload: {
        kind: "instructions",
        usage: "Answer in English.",
        author: { createdIn: "operator" },
      },
    });
    expect(buildInstructionsVersionPayload({ usage: "" }).error).toBe("Usage is required.");
    expect(buildInstructionsVersionPayload({ usage: "x".repeat(64 * 1024 + 1) }).error).toMatch(/64 KB/);
  });
});

describe("default node of a new plane", () => {
  it("prefers the connected local node for single-machine plane defaults", () => {
    const hosts = [
      {
        node_name: "store01",
        state: "connected",
        roles: ["storage"],
      },
      {
        node_name: "hostd-node",
        state: "connected",
        roles: ["storage", "compute"],
        gpu_count: 1,
      },
    ];

    expect(buildHostNodeOptions(hosts).map((host) => host.node_name)).toEqual([
      "hostd-node",
      "store01",
    ]);
    expect(chooseDefaultPlaneNode(hosts, "execution")).toBe("hostd-node");
    expect(chooseDefaultPlaneNode(hosts, "storage")).toBe("hostd-node");
  });

  it("keeps single-machine defaults on the connected local node even with stale remote storage", () => {
    const hosts = [
      {
        node_name: "store01",
        state: "connected",
        roles: ["storage"],
      },
      {
        node_name: "local-hostd",
        state: "connected",
        roles: ["compute"],
        gpu_count: 1,
      },
    ];

    expect(chooseDefaultPlaneNode(hosts, "execution")).toBe("local-hostd");
    expect(chooseDefaultPlaneNode(hosts, "storage")).toBe("local-hostd");
  });

  it("uses role-specific defaults for distributed production nodes", () => {
    const hosts = [
      {
        node_name: "buildhost",
        session_state: "connected",
        derived_role: "compute",
        capacity_summary: {
          gpu_count: 4,
          storage_root: "/var/lib/naim/storage",
        },
      },
      {
        node_name: "store01",
        session_state: "connected",
        derived_role: "storage",
        capacity_summary: {
          gpu_count: 0,
          storage_root: "/mnt/sample-pool/naim/storage",
        },
      },
    ];

    expect(chooseDefaultPlaneNode(hosts, "execution")).toBe("buildhost");
    expect(chooseDefaultPlaneNode(hosts, "storage")).toBe("store01");
  });

  it("does not propose a storage node with a GPU for execution", () => {
    const hosts = [
      { node_name: "a", session_state: "connected", derived_role: "storage", capacity_summary: { gpu_count: 2 } },
      { node_name: "b", session_state: "connected", derived_role: "compute", capacity_summary: { gpu_count: 1 } },
    ];

    expect(chooseDefaultPlaneNode(hosts, "execution")).toBe("b");
  });
});

describe("plane dashboard skills summary", () => {
  it("formats disabled skills summary", () => {
    expect(
      formatPlaneDashboardSkillsSummary({
        enabled: false,
        enabled_count: 3,
        total_count: 5,
      }),
    ).toEqual({
      value: 0,
      meta: "disabled",
    });
  });

  it("formats enabled skills summary with counts", () => {
    expect(
      formatPlaneDashboardSkillsSummary({
        enabled: true,
        enabled_count: 2,
        total_count: 5,
      }),
    ).toEqual({
      value: 2,
      meta: "enabled / 5 total",
    });
  });
});

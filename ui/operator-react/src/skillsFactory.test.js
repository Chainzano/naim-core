import { describe, expect, it } from "vitest";
import React from "react";
import { renderToStaticMarkup } from "react-dom/server";

import { buildDesiredStateV2FromForm } from "./planeEditor/desiredState.js";
import { buildHostNodeOptions, chooseDefaultPlaneNode } from "./planeEditor/formHelpers.js";
import { buildNewPlaneFormState, buildNewPlaneFormStateWithNodes, buildPlaneFormStateFromDesiredStateV2 } from "./planeEditor/formState.js";
import { updatePlaneDialogForm } from "./planeEditor/controls.jsx";
import { validatePlaneV2Form } from "./planeEditor/validation.js";
import { PlaneEditor } from "./pages/PlaneEditorPage.jsx";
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

describe("planeV2Form SkillsFactory mapping", () => {
  it.each(["cpu", "cuda", "rocm", "vulkan"])("preserves the %s GPU backend when saving a plane", (backend) => {
    const original = buildDesiredStateV2FromForm(buildNewPlaneFormState());
    original.runtime.gpu_backend = backend;
    const form = buildPlaneFormStateFromDesiredStateV2(original);
    form.systemPrompt = "Updated prompt";
    expect(buildDesiredStateV2FromForm(form).runtime.gpu_backend).toBe(backend);
  });

  it("uses CUDA for a plane without an explicit GPU backend", () => {
    const original = buildDesiredStateV2FromForm(buildNewPlaneFormState());
    delete original.runtime.gpu_backend;
    expect(buildDesiredStateV2FromForm(buildPlaneFormStateFromDesiredStateV2(original)).runtime.gpu_backend).toBe("cuda");
  });

  it("preserves Vulkan and drops the legacy llama.cpp backend when saving an unrelated edit", () => {
    const original = buildDesiredStateV2FromForm(buildNewPlaneFormState());
    original.runtime.gpu_backend = "vulkan";
    original.runtime.distributed_backend = "local";
    const form = buildPlaneFormStateFromDesiredStateV2(original);
    form.systemPrompt = "Updated prompt";
    const saved = buildDesiredStateV2FromForm(form);
    expect(saved.runtime.gpu_backend).toBe("vulkan");
    expect(saved.runtime.distributed_backend).toBeUndefined();
  });

  it("derives served model and server names from plane name by default", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "Maglev Web";

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.model.served_model_name).toBe("maglev-web");
    expect(desiredState.network.server_name).toBe("maglev-web.local");
  });

  it("does not emit a post-deploy hook unless one is configured", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "no-hook-plane";

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.hooks).toBeUndefined();
  });

  it("round-trips factory skill ids through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "skills-plane";
    form.modelPath = "/models/qwen";
    form.skillsEnabled = true;
    form.factorySkillIds = ["skill-alpha", "skill-beta"];

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.skills).toEqual({
      enabled: true,
      factory_skill_ids: ["skill-alpha", "skill-beta"],
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.factorySkillIds).toEqual(["skill-alpha", "skill-beta"]);
  });

  it("round-trips secured connection user ids through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "secured-plane";
    form.modelPath = "/models/qwen";
    form.securedConnectionEnabled = true;
    form.securedConnectionUserIds = ["scu-alpha", "scu-beta"];

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.protected).toBe(true);
    expect(desiredState.features.secured_connection).toEqual({
      enabled: true,
      user_ids: ["scu-alpha", "scu-beta"],
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.securedConnectionEnabled).toBe(true);
    expect(reparsed.securedConnectionUserIds).toEqual(["scu-alpha", "scu-beta"]);
  });

  it("clears stale plane dialog errors when the form changes", () => {
    let dialog = {
      form: buildNewPlaneFormState(),
      text: "",
      error: "Model Library selection is required when model source type is library.",
    };
    const setDialog = (updater) => {
      dialog = typeof updater === "function" ? updater(dialog) : updater;
    };

    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      planeName: "updated-plane",
    }));

    expect(dialog.error).toBe("");
    expect(dialog.text).toContain('"plane_name": "updated-plane"');
  });

  it("warns when factory selections exist while Skills is disabled", () => {
    const form = buildNewPlaneFormState();
    form.modelPath = "/models/qwen";
    form.factorySkillIds = ["skill-alpha"];
    const validation = validatePlaneV2Form(form);
    expect(validation.warnings).toContain(
      "Selected Skills Factory records are ignored until Skills is enabled.",
    );
  });

  it("round-trips browsing capability through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "browsing-plane";
    form.modelPath = "/models/qwen";
    form.browsingEnabled = true;
    form.browserSessionEnabled = true;
    form.renderedBrowserEnabled = true;
    form.browsingLoginEnabled = false;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.webgateway).toEqual({
      enabled: true,
      policy: {
        browser_session_enabled: true,
        rendered_browser_enabled: true,
        login_enabled: false,
        max_search_results: 8,
        max_fetch_bytes: 262144,
        max_browser_sessions: 16,
        browser_session_idle_timeout_seconds: 900,
      },
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.browsingEnabled).toBe(true);
    expect(reparsed.browserSessionEnabled).toBe(true);
    expect(reparsed.renderedBrowserEnabled).toBe(true);
  });

  it("loads legacy browsing desired state into WebGateway form fields", () => {
    const reparsed = buildPlaneFormStateFromDesiredStateV2({
      version: 2,
      plane_name: "legacy-browsing-plane",
      plane_mode: "llm",
      model: { source: { type: "library", path: "/models/qwen" } },
      browsing: {
        enabled: true,
        policy: {
          browser_session_enabled: true,
          rendered_browser_enabled: false,
          login_enabled: true,
          max_search_results: 4,
          max_fetch_bytes: 65536,
          max_browser_sessions: 6,
          browser_session_idle_timeout_seconds: 300,
        },
      },
    });
    expect(reparsed.browsingEnabled).toBe(true);
    expect(reparsed.browserSessionEnabled).toBe(true);
    expect(reparsed.renderedBrowserEnabled).toBe(false);
    expect(reparsed.browsingLoginEnabled).toBe(true);
    expect(reparsed.browsingMaxSearchResults).toBe(4);
    expect(reparsed.browsingMaxFetchBytes).toBe(65536);
    expect(reparsed.browsingMaxBrowserSessions).toBe(6);
    expect(reparsed.browsingSessionIdleTimeoutSeconds).toBe(300);
  });

  it("round-trips knowledge base selection through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "knowledge-plane";
    form.modelPath = "/models/qwen";
    form.knowledgeEnabled = true;
    form.selectedKnowledgeIds = ["knowledge.alpha", "knowledge.beta"];

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.knowledge).toEqual({
      enabled: true,
      service_id: "kv_default",
      selection_mode: "latest",
      selected_knowledge_ids: ["knowledge.alpha", "knowledge.beta"],
      context_policy: {
        include_graph: true,
        max_graph_depth: 1,
        token_budget: 12000,
      },
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.knowledgeEnabled).toBe(true);
    expect(reparsed.selectedKnowledgeIds).toEqual(["knowledge.alpha", "knowledge.beta"]);
  });

  it("round-trips turboquant capability through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "turboquant-plane";
    form.modelPath = "/models/qwen";
    form.turboquantEnabled = true;
    form.turboquantCacheTypeK = "turbo4";
    form.turboquantCacheTypeV = "turbo4";

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.features).toEqual({
      turboquant: {
        enabled: true,
        cache_type_k: "turbo4",
        cache_type_v: "turbo4",
      },
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.turboquantEnabled).toBe(true);
    expect(reparsed.turboquantCacheTypeK).toBe("turbo4");
    expect(reparsed.turboquantCacheTypeV).toBe("turbo4");
  });

  it("round-trips vLLM MoE tuned config folder through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "moe-plane";
    form.modelPath = "/models/qwen";
    form.runtimeEngine = "vllm";
    form.distributedBackend = "mp";
    form.vllmQuantization = "fp8";
    form.vllmTunedConfigEnabled = true;
    form.vllmTunedConfigFolder = "/naim/shared/control/moe-plane/vllm-tuned-configs";

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.runtime.vllm_tuned_config_folder).toBe(
      "/naim/shared/control/moe-plane/vllm-tuned-configs",
    );

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.runtimeEngine).toBe("vllm");
    expect(reparsed.vllmTunedConfigEnabled).toBe(true);
    expect(reparsed.vllmTunedConfigFolder).toBe(
      "/naim/shared/control/moe-plane/vllm-tuned-configs",
    );
  });

  it("round-trips vLLM MTP speculative decoding through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "mtp-plane";
    form.modelPath = "/models/qwen";
    form.runtimeEngine = "vllm";
    form.distributedBackend = "mp";
    form.mtpEnabled = true;
    form.mtpTokens = 1;
    form.prefixCachingEnabled = false;
    form.maxNumBatchedTokens = 4096;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.runtime.speculative_config).toEqual({
      method: "mtp",
      num_speculative_tokens: 1,
    });
    expect(desiredState.runtime.enable_prefix_caching).toBe(false);
    expect(desiredState.runtime.max_num_batched_tokens).toBe(4096);

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.mtpEnabled).toBe(true);
    expect(reparsed.mtpTokens).toBe(1);
    expect(reparsed.prefixCachingEnabled).toBe(false);
    expect(reparsed.maxNumBatchedTokens).toBe(4096);
  });

  it("round-trips llama.cpp MTP speculative decoding without a distributed backend", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "llama-mtp-plane";
    form.modelPath = "/models/qwen4.gguf";
    form.runtimeEngine = "llama.cpp";
    form.mtpEnabled = true;
    form.mtpTokens = 2;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.runtime.distributed_backend).toBeUndefined();
    expect(desiredState.runtime.speculative_config).toEqual({
      method: "mtp",
      num_speculative_tokens: 2,
    });
    const reparsed = buildPlaneFormStateFromDesiredStateV2({
      ...desiredState,
      runtime: { ...desiredState.runtime, distributed_backend: "llama_rpc" },
    });
    expect(reparsed.mtpEnabled).toBe(true);
    expect(reparsed.mtpTokens).toBe(2);
    expect(buildDesiredStateV2FromForm(reparsed).runtime.distributed_backend).toBeUndefined();
  });

  it("round-trips a llama.cpp plane without the prompt cache", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "llama-managed-plane";
    form.modelPath = "/models/qwen4.gguf";
    form.runtimeEngine = "llama.cpp";
    expect(buildDesiredStateV2FromForm(form).runtime.enable_prefix_caching).toBe(true);

    form.prefixCachingEnabled = false;
    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.runtime.enable_prefix_caching).toBe(false);
    expect(desiredState.runtime.prefix_match_unit).toBeUndefined();
    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.prefixCachingEnabled).toBe(false);
    expect(buildDesiredStateV2FromForm(reparsed).runtime.enable_prefix_caching).toBe(false);
  });

  it("round-trips the vLLM prefix match unit through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "prefix-match-plane";
    form.modelPath = "/models/qwen";
    form.runtimeEngine = "vllm";
    form.distributedBackend = "mp";
    form.vllmPrefixMatchUnit = 16;

    expect(validatePlaneV2Form(form).errors).not.toContain(
      "vLLM prefix match unit must be a whole number from 0 to 65536.",
    );
    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.runtime.prefix_match_unit).toBe(16);
    expect(buildPlaneFormStateFromDesiredStateV2(desiredState).vllmPrefixMatchUnit).toBe(16);

    form.prefixCachingEnabled = false;
    expect(buildDesiredStateV2FromForm(form).runtime.prefix_match_unit).toBeUndefined();
    form.prefixCachingEnabled = true;
    form.vllmPrefixMatchUnit = "1.5";
    expect(validatePlaneV2Form(form).errors).toContain(
      "vLLM prefix match unit must be a whole number from 0 to 65536.",
    );
  });

  it("round-trips context compression capability through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "compression-plane";
    form.modelPath = "/models/qwen";
    form.contextCompressionEnabled = true;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.features).toEqual({
      context_compression: {
        enabled: true,
        mode: "auto",
        target: "dialog_and_knowledge",
        memory_priority: "balanced",
      },
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.contextCompressionEnabled).toBe(true);
    expect(reparsed.contextCompressionMode).toBe("auto");
    expect(reparsed.contextCompressionTarget).toBe("dialog_and_knowledge");
    expect(reparsed.contextCompressionMemoryPriority).toBe("balanced");
  });

  it("round-trips on-demand tool disclosure through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "tool-disclosure-plane";
    form.modelPath = "/models/qwen";
    form.toolDisclosureEnabled = true;
    form.toolDisclosureMinimumSchemaBytes = 24576;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.features.tool_disclosure).toEqual({
      enabled: true,
      minimum_schema_bytes: 24576,
    });
    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.toolDisclosureEnabled).toBe(true);
    expect(reparsed.toolDisclosureMinimumSchemaBytes).toBe(24576);
  });

  it("round-trips voice listener capability through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "voice-plane";
    form.modelPath = "/models/qwen";
    form.voiceListenerEnabled = true;
    form.voiceListenerWakePhrase = "Hey Naim";
    form.voiceListenerLanguage = "auto";
    form.voiceListenerModelPath = "/models/whisper/ggml-large-v3-turbo-q5_0.bin";
    form.voiceListenerModelRef = "ggml-large-v3-turbo-q5_0.bin";
    form.voiceListenerModelNodeName = "store01";
    form.voiceListenerModelPaths = ["/models/whisper/ggml-large-v3-turbo-q5_0.bin"];
    form.voiceListenerModelMountPath = "/models/whisper/ggml-large-v3-turbo-q5_0.bin";

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.features.voice_listener).toEqual({
      enabled: true,
      wake_phrase: "Hey Naim",
      language: "auto",
      model: {
        name: "ggml-large-v3-turbo-q5_0.bin",
        source: {
          type: "library",
          path: "/models/whisper/ggml-large-v3-turbo-q5_0.bin",
          node: "store01",
          paths: ["/models/whisper/ggml-large-v3-turbo-q5_0.bin"],
        },
        mount_path: "/models/whisper/ggml-large-v3-turbo-q5_0.bin",
        env: "WHISPER_MODEL_PATH",
        required: true,
      },
      env: {
        HOST: "0.0.0.0",
        PORT: "18140",
        VOICE_ASR_LANGUAGE: "auto",
        VOICE_ASR_THREADS: "8",
        VOICE_LISTENER_WAKE_PHRASE: "Hey Naim",
      },
      storage: {
        mount_path: "/naim/private",
        size_gb: 1,
      },
    });
    expect(desiredState.resources.voice_module).toEqual({
      gpu_enabled: true,
      gpu_fraction: 0.2,
      memory_cap_mb: 4096,
      share_mode: "shared",
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.voiceListenerEnabled).toBe(true);
    expect(reparsed.voiceListenerWakePhrase).toBe("Hey Naim");
    expect(reparsed.voiceListenerModelPath).toBe("/models/whisper/ggml-large-v3-turbo-q5_0.bin");
  });

  it("round-trips voice maker capability through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "voice-maker-plane";
    form.modelPath = "/models/qwen";
    form.voiceMakerEnabled = true;
    form.voiceMakerLanguage = "ru";
    form.voiceMakerModelPath = "/models/tts/Qwen3-TTS-12Hz-1.7B-Base";
    form.voiceMakerModelRef = "Qwen/Qwen3-TTS-12Hz-1.7B-Base";
    form.voiceMakerModelNodeName = "store01";
    form.voiceMakerModelPaths = ["/models/tts/Qwen3-TTS-12Hz-1.7B-Base"];

    const desiredState = buildDesiredStateV2FromForm(form);
    const voiceMaker = desiredState.features.voice_maker;
    expect(voiceMaker).toMatchObject({
      enabled: true,
      engine: "qwen3-tts-vllm-omni",
      language: "ru",
      supported_languages: ["ru", "en", "de"],
      format: "pcm_s16le",
      model: {
        name: "Qwen/Qwen3-TTS-12Hz-1.7B-Base",
        source: {
          type: "library",
          path: "/models/tts/Qwen3-TTS-12Hz-1.7B-Base",
          node: "store01",
          paths: ["/models/tts/Qwen3-TTS-12Hz-1.7B-Base"],
        },
        mount_path: "/models/qwen3-tts",
        env: "QWEN3_TTS_MODEL_PATH",
        required: true,
      },
    });
    expect(voiceMaker).not.toHaveProperty("instruct");
    expect(voiceMaker).not.toHaveProperty("voice_mode");
    expect(Object.keys(voiceMaker.env).filter((key) => key.startsWith("OMNIVOICE_"))).toEqual([]);
    expect(desiredState.resources.voice_maker).toEqual({
      gpu_enabled: true,
      gpu_fraction: 0.35,
      memory_cap_mb: 16384,
      share_mode: "shared",
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.voiceMakerEnabled).toBe(true);
    expect(reparsed.voiceMakerPrewarm).toBe(true);
    expect(reparsed.voiceMakerModelPath).toBe("/models/tts/Qwen3-TTS-12Hz-1.7B-Base");
    expect(reparsed.voiceMakerModelMountPath).toBe("/models/qwen3-tts");
  });

  it("preserves interaction runtime image through desired state v2 round-trip", () => {
    const desiredState = {
      ...buildDesiredStateV2FromForm(buildNewPlaneFormState()),
      plane_name: "interaction-image-plane",
      model: {
        source: { type: "library", ref: "Qwen/Qwen3.6-35B-A3B" },
        materialization: { mode: "prepare_on_worker" },
        served_model_name: "interaction-image-plane",
      },
      interaction: {
        image: "registry.example.org/naim/interaction-runtime@sha256:feedface",
        system_prompt: "Preserve interaction image",
        thinking_enabled: false,
        default_response_language: "ru",
        supported_response_languages: ["en", "de", "uk", "ru"],
        follow_user_language: true,
      },
    };

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    const rebuilt = buildDesiredStateV2FromForm(reparsed);
    expect(rebuilt.interaction.image).toBe(
      "registry.example.org/naim/interaction-runtime@sha256:feedface",
    );
  });

  it("round-trips multiple feature toggles through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "combined-feature-plane";
    form.modelPath = "/models/qwen";
    form.contextCompressionEnabled = true;
    form.turboquantEnabled = true;
    form.maglevServiceEnabled = true;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.features).toEqual({
      context_compression: {
        enabled: true,
        mode: "auto",
        target: "dialog_and_knowledge",
        memory_priority: "balanced",
      },
      turboquant: {
        enabled: true,
        cache_type_k: "turbo4",
        cache_type_v: "turbo4",
      },
      maglev_service: {
        enabled: true,
      },
    });
  });

  it("round-trips multiple app containers through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "multi-app-plane";
    form.modelPath = "/models/qwen";
    form.appEnabled = true;
    form.appImage = "example/app:dev";
    form.appStartType = "script";
    form.appStartValue = "node server.js";
    form.extraApps = [
      {
        name: "market-ingest",
        enabled: true,
        image: "example/app:dev",
        startType: "script",
        startValue: "node market-collector.js",
        hostPort: "",
        containerPort: "",
        envText: "CYPHER_MARKET_COLLECTOR_ENABLED=true",
        storageEnabled: true,
        storageSizeGb: "5",
        storageMountPath: "/naim/private",
      },
    ];

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.app).toBeUndefined();
    expect(desiredState.apps).toHaveLength(2);
    expect(desiredState.apps[0]).toMatchObject({
      primary: true,
      enabled: true,
      image: "example/app:dev",
    });
    expect(desiredState.apps[1]).toMatchObject({
      name: "market-ingest",
      primary: false,
      enabled: true,
      image: "example/app:dev",
      storage: { size_gb: 5, mount_path: "/naim/private" },
    });
    expect(desiredState.apps[1].node).toBeUndefined();
    expect(desiredState.apps[1].volumes).toBeUndefined();

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.appEnabled).toBe(true);
    expect(reparsed.extraApps).toHaveLength(1);
    expect(reparsed.extraApps[0].name).toBe("market-ingest");
    expect(reparsed.extraApps[0].startValue).toBe("node market-collector.js");
    expect(reparsed.extraApps[0].storageEnabled).toBe(true);
    expect(reparsed.extraApps[0].storageSizeGb).toBe(5);
  });

  it("does not serialize turboquant for compute planes", () => {
    const form = buildNewPlaneFormState();
    form.planeMode = "compute";
    form.turboquantEnabled = true;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.features).toBeUndefined();
  });

  it("does not serialize context compression for compute planes", () => {
    const form = buildNewPlaneFormState();
    form.planeMode = "compute";
    form.contextCompressionEnabled = true;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.features).toBeUndefined();
  });

  it("round-trips placement execution node and external app host through desired state v2", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "placement-ui-plane";
    form.modelPath = "/models/qwen";
    form.executionNode = "worker-node-a";
    form.appEnabled = true;
    form.appImage = "example/app:dev";
    form.appHostEnabled = true;
    form.appHostAddress = "10.0.0.15";
    form.appHostAuthMode = "ssh-key";
    form.appHostSshKeyPath = "/home/test/.ssh/id_ed25519";

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.placement).toEqual({
      execution_node: "worker-node-a",
      app_host: {
        address: "10.0.0.15",
        ssh_key_path: "/home/test/.ssh/id_ed25519",
      },
    });

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.executionNode).toBe("worker-node-a");
    expect(reparsed.appHostEnabled).toBe(true);
    expect(reparsed.appHostAddress).toBe("10.0.0.15");
    expect(reparsed.appHostAuthMode).toBe("ssh-key");
    expect(reparsed.appHostSshKeyPath).toBe("/home/test/.ssh/id_ed25519");
  });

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
        roles: ["storage", "worker"],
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
        roles: ["worker"],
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
        derived_role: "worker",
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

    const form = buildNewPlaneFormStateWithNodes(hosts);
    expect(form.executionNode).toBe("buildhost");
    expect(form.materializationSourceNodeName).toBe("store01");
  });

  it("places services on the execution node and workers on worker nodes", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "placement-clean-plane";
    form.modelPath = "/models/qwen";
    form.executionNode = "infer-node";
    form.workers = 2;
    form.workerNodes = "gpu-a, gpu-b";
    form.workerGpuDevice = "0";
    form.appEnabled = true;
    form.appImage = "example/app:dev";
    form.appStorageEnabled = true;
    form.appStorageSizeGb = 4;

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.placement).toEqual({
      execution_node: "infer-node",
      worker_nodes: ["gpu-a", "gpu-b"],
    });
    expect(desiredState.topology).toBeUndefined();
    expect(desiredState.worker).toEqual({ gpu_device: "0" });
    expect(desiredState.app.storage).toEqual({ size_gb: 4, mount_path: "/naim/private" });
    expect(desiredState.app.volumes).toBeUndefined();
    expect(validatePlaneV2Form(form).errors.filter((error) => error.includes("worker node"))).toEqual(
      [],
    );

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.executionNode).toBe("infer-node");
    expect(reparsed.workerNodes).toBe("gpu-a, gpu-b");
    expect(reparsed.appStorageEnabled).toBe(true);

    form.workerNodes = "gpu-a";
    expect(validatePlaneV2Form(form).errors).toContain(
      "Give one worker node for each worker, or no worker nodes.",
    );
  });

  it("puts plane services on their own nodes", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "service-nodes-plane";
    form.modelPath = "/models/qwen";
    form.executionNode = "buildhost";
    form.appEnabled = true;
    form.appImage = "example/app:dev";
    form.appNode = "store01";
    form.officeNode = " store01 ";

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.placement).toEqual({
      execution_node: "buildhost",
      services: { app: "store01", office: "store01" },
    });
    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.appNode).toBe("store01");
    expect(reparsed.officeNode).toBe("store01");
    expect(reparsed.skillsNode).toBe("");

    form.appHostEnabled = true;
    form.appHostAddress = "app.example";
    expect(validatePlaneV2Form(form).errors).toContain(
      "Use the app node or the external app host, not both.",
    );
  });

  it("serializes and reparses worker-prepared library model selection", () => {
    const form = buildNewPlaneFormState();
    form.planeName = "ux-plane-smoke";
    form.modelRef = "Qwen/Qwen3.5-9B-Q8_0";
    form.materializationMode = "prepare_on_worker";
    form.materializationLocalPath =
      "/mnt/sample-pool/naim/storage/gguf/Qwen/Qwen3.5-9B-Q8_0/Qwen3.5-9B-Q8_0.gguf";
    form.materializationSourceNodeName = "store01";
    form.materializationSourcePaths = [
      "/mnt/sample-pool/naim/storage/gguf/Qwen/Qwen3.5-9B-Q8_0/Qwen3.5-9B-Q8_0.gguf",
    ];
    form.materializationSourceFormat = "gguf";
    form.materializationSourceQuantization = "Q8_0";
    form.modelQuantization = "Q8_0";
    form.modelTargetFilename = "Qwen3.5-9B-Q8_0.gguf";
    form.servedModelName = "ux-plane-smoke-qwen";
    form.servedModelNameManual = true;
    form.executionNode = "buildhost";
    form.workerGpuDevice = "1";
    form.gatewayPort = 18284;
    form.inferencePort = 18294;

    const validation = validatePlaneV2Form(form);
    expect(validation.errors).toEqual([]);

    const desiredState = buildDesiredStateV2FromForm(form);
    expect(desiredState.model).toMatchObject({
      source: {
        type: "library",
        ref: "Qwen/Qwen3.5-9B-Q8_0",
      },
      served_model_name: "ux-plane-smoke-qwen",
      materialization: {
        mode: "prepare_on_worker",
        source_node_name: "store01",
        source_format: "gguf",
        source_quantization: "Q8_0",
        quantization: "Q8_0",
      },
      target_filename: "Qwen3.5-9B-Q8_0.gguf",
    });
    expect(desiredState.network.gateway_port).toBe(18284);
    expect(desiredState.network.inference_port).toBe(18294);

    const reparsed = buildPlaneFormStateFromDesiredStateV2(desiredState);
    expect(reparsed.modelRef).toBe("Qwen/Qwen3.5-9B-Q8_0");
    expect(reparsed.materializationSourceNodeName).toBe("store01");
    expect(reparsed.materializationSourcePaths).toEqual(form.materializationSourcePaths);
    expect(reparsed.modelQuantization).toBe("Q8_0");
    expect(reparsed.workerGpuDevice).toBe("1");
  });

  it("validates required execution-node fields for external app host", () => {
    const form = buildNewPlaneFormState();
    form.modelPath = "/models/qwen";
    form.executionNode = "";
    form.appHostEnabled = true;

    const validation = validatePlaneV2Form(form);
    expect(validation.errors).toContain("Execution node is required.");
    expect(validation.errors).toContain("External app host requires the app container to be enabled.");
    expect(validation.errors).toContain("External app host address is required.");
    expect(validation.errors).toContain("External app host SSH key path is required.");
  });

  it("warns when browser sessions are enabled without browsing", () => {
    const form = buildNewPlaneFormState();
    form.modelPath = "/models/qwen";
    form.browserSessionEnabled = true;
    const validation = validatePlaneV2Form(form);
    expect(validation.warnings).toContain(
      "Browser sessions are ignored until Isolated Browsing is enabled.",
    );
  });

  it("requires worker image and start for compute planes", () => {
    const form = buildNewPlaneFormState();
    form.planeMode = "compute";
    const validation = validatePlaneV2Form(form);
    expect(validation.errors).toContain("Worker image is required for compute planes.");
    expect(validation.errors).toContain("Worker start is required for compute planes.");
  });
});

describe("PlaneEditor", () => {
  function renderStep(step) {
    return renderToStaticMarkup(
      React.createElement(PlaneEditor, {
        dialog: {
          open: true,
          mode: "new",
          planeName: "",
          planeState: "",
          text: "{}",
          form: buildNewPlaneFormState(),
          originalSkillsEnabled: false,
          busy: false,
          error: "",
        },
        setDialog: () => {},
        step,
        onStepChange: () => {},
        onClose: () => {},
        onSave: () => {},
        modelLibraryItems: [],
        skillsFactoryItems: [],
        skillsFactoryGroups: [],
      }),
    );
  }

  it("renders each step with explicit skillsFactoryGroups prop", () => {
    expect(renderStep("basics")).toContain("New plane");
    expect(renderStep("model")).toContain("Runtime engine");
    const features = renderStep("features");
    expect(features).toContain("Isolated Browsing");
    expect(features).toContain("Context Compression");
    expect(features).toContain("TurboQuant");
    expect(renderStep("advanced")).toContain("Generated JSON");
    expect(renderStep("basics")).not.toContain("Generated JSON");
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

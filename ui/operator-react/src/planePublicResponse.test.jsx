import { describe, expect, it } from "vitest";
import { buildNewPlaneFormState, buildPlaneFormStateFromDesiredStateV2 } from "./planeEditor/formState.js";
import { buildDesiredStateV2FromForm } from "./planeEditor/desiredState.js";
import { validatePlaneV2Form } from "./planeEditor/validation.js";

const featureFields = [
  ["responseStreamingEnabled", "response_streaming_enabled", true, "Response streaming"],
  ["actionExplanationsEnabled", "action_explanations_enabled", false, "Action explanations"],
  ["thinkingEnabled", "thinking_enabled", false, "Thinking"],
  ["reasoningSummariesEnabled", "reasoning_summaries_enabled", false, "Reasoning summaries"],
  ["intermediateOutputEnabled", "intermediate_output_enabled", false],
];
const skillError = "Public responses require Skills and an attached response Skill.";
const protocolError = "Select public-v1 in Response protocol and diagnostics.";
const thinkingError = "Reasoning summaries require thinking.";
const parserError = "Reasoning summaries require a runtime reasoning parser. Select vLLM and set Reasoning parser in Runtime tuning.";

function publicForm(overrides = {}) {
  return {
    ...buildNewPlaneFormState(),
    modelRef: "test/model",
    materializationSourceNodeName: "storage-node",
    materializationSourcePaths: ["/models/test-model"],
    executionNode: "test-node",
    skillsEnabled: true,
    factorySkillIds: ["response-skill"],
    responseProtocol: "public-v1",
    responseSkillId: "response-skill",
    runtimeEngine: "vllm",
    distributedBackend: "local",
    vllmReasoningParser: "configured-parser",
    ...overrides,
  };
}

describe("plane public response", () => {
  it("uses independent defaults for new and existing planes", () => {
    const newForm = buildNewPlaneFormState();
    const existingForm = buildPlaneFormStateFromDesiredStateV2({ version: 2, interaction: {} });
    for (const [key, , defaultValue] of featureFields) {
      expect(newForm[key]).toBe(defaultValue);
      expect(existingForm[key]).toBe(defaultValue);
    }
    expect(newForm.responseProtocol).toBe("default");
    expect(existingForm.responseProtocol).toBe("default");
    expect(validatePlaneV2Form(publicForm({
      responseProtocol: "default", skillsEnabled: false, responseSkillId: "", factorySkillIds: [],
    })).errors).toEqual([]);
  });

  it.each([undefined, "default", "public-v1"])("preserves existing protocol %s", (protocol) => {
    const state = buildDesiredStateV2FromForm(publicForm());
    if (protocol === undefined) delete state.interaction.response_protocol;
    else state.interaction.response_protocol = protocol;
    const restored = buildPlaneFormStateFromDesiredStateV2(state);
    expect(restored.responseProtocol).toBe(protocol ?? "default");
    expect(buildDesiredStateV2FromForm(restored).interaction.response_protocol).toBe(protocol ?? "default");
    expect(restored.responseSkillId).toBe("response-skill");
  });

  it.each(Array.from({ length: 32 }, (_, index) => index))(
    "round trips independent feature combination %i without changing protocol",
    (mask) => {
      const form = publicForm({ responseProtocol: "default" });
      featureFields.forEach(([key], index) => { form[key] = Boolean(mask & (1 << index)); });
      const state = buildDesiredStateV2FromForm(form);
      const restored = buildPlaneFormStateFromDesiredStateV2(state);
      for (const [key, wireKey] of featureFields) {
        expect(state.interaction[wireKey]).toBe(form[key]);
        expect(restored[key]).toBe(form[key]);
      }
      expect(state.interaction.response_protocol).toBe("default");
    },
  );

  it.each(featureFields.slice(0, 4))("rejects a non-boolean %s", (key, wireKey, defaultValue, label) => {
    const form = publicForm({ [key]: "false" });
    const state = buildDesiredStateV2FromForm(publicForm());
    state.interaction[wireKey] = "false";
    expect(validatePlaneV2Form(form).errors).toContain(`${label} must be a boolean.`);
    expect(validatePlaneV2Form(buildPlaneFormStateFromDesiredStateV2(state)).errors).toContain(`${label} must be a boolean.`);
  });

  it.each([
    { skillsEnabled: false },
    { responseSkillId: "" },
    { responseSkillId: "detached-skill" },
    { factorySkillIds: [] },
  ])("rejects missing or detached response Skill: %j", (overrides) => {
    expect(validatePlaneV2Form(publicForm(overrides)).errors).toContain(skillError);
  });

  it.each(["actionExplanationsEnabled", "reasoningSummariesEnabled"])(
    "%s requires the public protocol and attached canonical Skill",
    (key) => {
      const errors = validatePlaneV2Form(publicForm({
        [key]: true, thinkingEnabled: true, responseProtocol: "default", factorySkillIds: [],
      })).errors;
      expect(errors).toContain(protocolError);
      expect(errors).toContain(skillError);
    },
  );

  it("allows action explanations without streaming, thinking, or a parser", () => {
    expect(validatePlaneV2Form(publicForm({
      actionExplanationsEnabled: true,
      responseStreamingEnabled: false,
      thinkingEnabled: false,
      runtimeEngine: "llama.cpp",
      distributedBackend: "llama_rpc",
      vllmReasoningParser: "",
    })).errors).toEqual([]);
  });

  it.each(["", "   "])("requires a parser for public thinking with parser %j", (parser) => {
    const form = publicForm({ thinkingEnabled: true, vllmReasoningParser: parser });
    expect(validatePlaneV2Form(form).errors).toContain(
      "Public-v1 thinking requires a runtime reasoning parser. Select vLLM and set Reasoning parser in Runtime tuning.",
    );
  });

  it("allows default-protocol thinking without a parser", () => {
    expect(validatePlaneV2Form(publicForm({
      responseProtocol: "default", thinkingEnabled: true, vllmReasoningParser: "",
    })).errors).toEqual([]);
  });

  it("rejects an inactive parser for public thinking without summaries", () => {
    expect(validatePlaneV2Form(publicForm({
      thinkingEnabled: true, runtimeEngine: "llama.cpp", distributedBackend: "llama_rpc",
    })).errors).toContain(
      "Public-v1 thinking requires a runtime reasoning parser. Select vLLM and set Reasoning parser in Runtime tuning.",
    );
  });

  it("requires thinking for summaries", () => {
    expect(validatePlaneV2Form(publicForm({ reasoningSummariesEnabled: true })).errors).toContain(thinkingError);
  });

  it.each(["", "   "])("does not infer parser support from model names with parser %j", (parser) => {
    expect(validatePlaneV2Form(publicForm({
      reasoningSummariesEnabled: true, thinkingEnabled: true,
      vllmReasoningParser: parser, modelRef: "Qwen/Qwen3.6-35B-A3B",
    })).errors).toContain(parserError);
  });

  it("rejects a parser value from an inactive runtime", () => {
    const form = publicForm({
      reasoningSummariesEnabled: true, thinkingEnabled: true,
      runtimeEngine: "llama.cpp", distributedBackend: "llama_rpc",
    });
    expect(validatePlaneV2Form(form).errors).toContain(parserError);
    expect(buildDesiredStateV2FromForm(form).runtime.reasoning_parser).toBeUndefined();
  });

  it("accepts summaries with an explicit parser and no action explanations or streaming", () => {
    const form = publicForm({
      reasoningSummariesEnabled: true, thinkingEnabled: true,
      responseStreamingEnabled: false, actionExplanationsEnabled: false,
      vllmReasoningParser: " configured-parser ",
    });
    expect(validatePlaneV2Form(form).errors).toEqual([]);
    const state = buildDesiredStateV2FromForm(form);
    expect(state.runtime.reasoning_parser).toBe("configured-parser");
    expect(validatePlaneV2Form(buildPlaneFormStateFromDesiredStateV2(state)).errors).toEqual([]);
  });

  it("keeps diagnostic output separate from public response features", () => {
    const form = publicForm({
      responseProtocol: "default", skillsEnabled: false,
      responseSkillId: "", factorySkillIds: [], intermediateOutputEnabled: true,
    });
    expect(validatePlaneV2Form(form).errors).toEqual([]);
    const restored = buildPlaneFormStateFromDesiredStateV2(buildDesiredStateV2FromForm(form));
    expect(restored.intermediateOutputEnabled).toBe(true);
    expect(restored.actionExplanationsEnabled).toBe(false);
    expect(restored.reasoningSummariesEnabled).toBe(false);
  });

  it("does not block compute planes on hidden interaction fields", () => {
    const form = publicForm({ planeMode: "compute", responseSkillId: "", reasoningSummariesEnabled: true });
    expect(validatePlaneV2Form(form).errors).not.toContain(skillError);
    expect(validatePlaneV2Form(form).errors).not.toContain(thinkingError);
    expect(buildDesiredStateV2FromForm(form).interaction).toBeUndefined();
  });
});

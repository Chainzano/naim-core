import { describe, expect, it } from "vitest";
import { buildNewPlaneFormState, buildPlaneFormStateFromDesiredStateV2 } from "./planeEditor/formState.js";
import { buildDesiredStateV2FromForm } from "./planeEditor/desiredState.js";
import { validatePlaneV2Form } from "./planeEditor/validation.js";

function inklingForm(overrides = {}) {
  return {
    ...buildNewPlaneFormState(),
    planeName: "reasoning-test",
    modelRef: "test/model",
    materializationSourceNodeName: "storage-node",
    materializationSourcePaths: ["/models/test-model"],
    executionNode: "test-node",
    runtimeEngine: "vllm",
    distributedBackend: "local",
    vllmReasoningParser: "inkling",
    ...overrides,
  };
}

const LIMIT_ERROR = "Reasoning limits must be";
const PHRASE_ERROR = "reasoning closing phrase";

describe("plane reasoning limits", () => {
  it("keeps limits and the closing phrase through a round trip", () => {
    const state = buildDesiredStateV2FromForm(inklingForm({
      reasoningLimitsEnabled: true,
      reasoningInstantBudget: 128,
      reasoningStandardBudget: 256,
      reasoningEndText: " I must answer now. ",
    }));
    expect(state.interaction.reasoning).toEqual({ instant_budget: 128, standard_budget: 256 });
    expect(state.runtime.reasoning_end_text).toBe("I must answer now.");
    const form = buildPlaneFormStateFromDesiredStateV2(state);
    expect(form.reasoningLimitsEnabled).toBe(true);
    expect(form.reasoningInstantBudget).toBe(128);
    expect(form.reasoningStandardBudget).toBe(256);
    expect(form.reasoningEndText).toBe("I must answer now.");
  });

  it("sends no limits when they are off", () => {
    expect(buildDesiredStateV2FromForm(inklingForm()).interaction.reasoning).toBeUndefined();
  });

  it("applies to every engine and parser", () => {
    for (const overrides of [
      { vllmReasoningParser: "deepseek_r1" },
      { vllmReasoningParser: "" },
      { runtimeEngine: "llama.cpp", distributedBackend: "llama_rpc", vllmReasoningParser: "" },
    ]) {
      const state = buildDesiredStateV2FromForm(inklingForm({
        ...overrides,
        reasoningLimitsEnabled: true,
        reasoningEndText: "I must answer now.",
      }));
      expect(state.interaction.reasoning).toEqual({ instant_budget: 128, standard_budget: 192 });
      expect(state.runtime.reasoning_end_text).toBe("I must answer now.");
    }
  });

  it("rejects an instant limit above the standard limit and markup in the phrase", () => {
    const limits = validatePlaneV2Form(inklingForm({
      reasoningLimitsEnabled: true,
      reasoningInstantBudget: 512,
      reasoningStandardBudget: 192,
    }));
    expect(limits.errors.some((error) => error.includes(LIMIT_ERROR))).toBe(true);
    const phrase = validatePlaneV2Form(inklingForm({ reasoningEndText: "Answer <|end|>" }));
    expect(phrase.errors.some((error) => error.includes(PHRASE_ERROR))).toBe(true);
    const valid = validatePlaneV2Form(inklingForm({
      reasoningLimitsEnabled: true,
      reasoningEndText: "I must answer now.",
    }));
    expect(valid.errors.some((error) => error.includes(LIMIT_ERROR) || error.includes(PHRASE_ERROR))).toBe(false);
  });
});

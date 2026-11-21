import { describe, expect, it } from "vitest";
import { buildNewPlaneFormState, buildPlaneFormStateFromDesiredStateV2 } from "./planeEditor/formState.js";
import { buildDesiredStateV2FromForm } from "./planeEditor/desiredState.js";

function vllmForm(overrides = {}) {
  return {
    ...buildNewPlaneFormState(),
    modelRef: "test/model",
    materializationSourceNodeName: "storage-node",
    materializationSourcePaths: ["/models/test-model"],
    executionNode: "test-node",
    runtimeEngine: "vllm",
    distributedBackend: "local",
    ...overrides,
  };
}

describe("plane vLLM tokenizer mode", () => {
  it("leaves the vLLM default out of the desired state", () => {
    expect(buildNewPlaneFormState().vllmTokenizerMode).toBe("auto");
    for (const value of ["auto", " ", ""]) {
      const state = buildDesiredStateV2FromForm(vllmForm({ vllmTokenizerMode: value }));
      expect(state.runtime.tokenizer_mode).toBeUndefined();
    }
  });

  it("keeps a model tokenizer mode through a round trip", () => {
    const state = buildDesiredStateV2FromForm(vllmForm({ vllmTokenizerMode: " inkling " }));
    expect(state.runtime.tokenizer_mode).toBe("inkling");
    expect(buildPlaneFormStateFromDesiredStateV2(state).vllmTokenizerMode).toBe("inkling");
  });

  it("does not send a tokenizer mode for llama.cpp", () => {
    const state = buildDesiredStateV2FromForm(vllmForm({
      runtimeEngine: "llama.cpp", distributedBackend: "llama_rpc", vllmTokenizerMode: "inkling",
    }));
    expect(state.runtime.tokenizer_mode).toBeUndefined();
  });
});

import { describe, expect, it } from "vitest";

import { buildDesiredStateV2FromForm } from "./desiredState.js";
import {
  applyMergePatch,
  buildPlaneDialogDesiredState,
  buildPlaneFormPatch,
  buildStoredPlaneDialogFields,
} from "./formPatch.js";
import { buildPlaneFormStateFromDesiredStateV2 } from "./formState.js";

// A local fixture with the fields that a full rebuild from the form removed
// or reset: skills.image, skills.publish, skills.programs.services,
// network.rendezvous_port, the knowledge context policy, the response
// languages and a model without writeback.
function storedPlane() {
  return {
    version: 2,
    plane_name: "keep-fields-demo",
    plane_mode: "llm",
    protected: false,
    runtime: {
      engine: "llama.cpp",
      gpu_backend: "cuda",
      workers: 1,
      max_model_len: 32768,
      max_num_seqs: 4,
      gpu_memory_utilization: 0.9,
      enable_prefix_caching: false,
    },
    network: {
      gateway_port: 18084,
      inference_port: 18094,
      server_name: "keep-fields-demo.local",
      rendezvous_port: 29500,
    },
    placement: { execution_node: "node-a" },
    resources: {
      worker: { placement_mode: "auto", share_mode: "exclusive", gpu_fraction: 1, memory_cap_mb: 24576 },
      shared_disk_gb: 40,
    },
    model: {
      source: { type: "library", path: "/models/demo/demo-q8.gguf" },
      materialization: {
        mode: "reference",
        local_path: "/models/demo/demo-q8.gguf",
        source_node_name: "node-b",
        keep_source: true,
      },
      served_model_name: "keep-fields-demo",
    },
    interaction: {
      system_prompt: "You answer about the demo.",
      response_streaming_enabled: true,
      default_response_language: "en",
      supported_response_languages: ["en", "de"],
      follow_user_language: false,
    },
    infer: { replicas: 2 },
    skills: {
      enabled: true,
      image: "registry.example/naim/skills:demo",
      publish: [{ host_port: 18200, container_port: 18200 }],
      programs: {
        enabled: true,
        services: { cluster: "http://cluster.example:18300" },
      },
    },
    knowledge: {
      enabled: true,
      service_id: "kv_demo",
      selection_mode: "latest",
      selected_knowledge_ids: ["knowledge-1"],
      context_policy: { include_graph: false, max_graph_depth: 1, token_budget: 512 },
    },
    app: { enabled: false },
  };
}

function openEditor(stored) {
  const form = buildPlaneFormStateFromDesiredStateV2(stored);
  return { mode: "edit", form, ...buildStoredPlaneDialogFields(stored, form) };
}

function save(dialog, changes) {
  const form = { ...dialog.form, ...changes };
  return {
    patch: buildPlaneFormPatch(dialog, form),
    desiredState: buildPlaneDialogDesiredState(dialog, form),
  };
}

describe("plane editor save of a stored plane", () => {
  it("a full rebuild from the form changes the fixture fields", () => {
    const rebuilt = buildDesiredStateV2FromForm(openEditor(storedPlane()).form);
    expect(rebuilt.network.rendezvous_port).toBeUndefined();
    expect(rebuilt.skills.image).toBeUndefined();
    expect(rebuilt.skills.publish).toBeUndefined();
    expect(rebuilt.skills.programs.services).toBeUndefined();
    expect(rebuilt.knowledge.context_policy).toEqual({ include_graph: true, max_graph_depth: 1, token_budget: 12000 });
    expect(rebuilt.interaction.supported_response_languages).not.toEqual(["en", "de"]);
    expect(rebuilt.model.materialization.writeback.enabled).toBe(true);
  });

  it("a save without changes sends no change and keeps the stored state", () => {
    const stored = storedPlane();
    const result = save(openEditor(stored), {});
    expect(result.patch).toEqual({});
    expect(result.desiredState).toEqual(storedPlane());
    expect(stored).toEqual(storedPlane());
  });

  it("a save keeps the GPU backends and images of the nodes", () => {
    const stored = storedPlane();
    stored.runtime.gpu_backend_by_node = { "node-b": "vulkan" };
    stored.infer.backend_images = { vulkan: "naim/infer-runtime:demo-vulkan" };
    stored.worker = { backend_images: { vulkan: "naim/worker-runtime:demo-vulkan" } };
    const result = save(openEditor(stored), { maxNumSeqs: 8 });
    expect(result.patch).toEqual({ runtime: { max_num_seqs: 8 } });
    expect(result.desiredState.runtime.gpu_backend_by_node).toEqual({ "node-b": "vulkan" });
    expect(result.desiredState.infer.backend_images).toEqual({ vulkan: "naim/infer-runtime:demo-vulkan" });
    expect(result.desiredState.worker.backend_images).toEqual({ vulkan: "naim/worker-runtime:demo-vulkan" });
  });

  it("a changed field is the only field in the patch", () => {
    const result = save(openEditor(storedPlane()), { maxNumSeqs: 8 });
    expect(result.patch).toEqual({ runtime: { max_num_seqs: 8 } });
    const expected = storedPlane();
    expected.runtime.max_num_seqs = 8;
    expect(result.desiredState).toEqual(expected);
  });

  it("a change in a section keeps the stored fields that the form does not show", () => {
    const result = save(openEditor(storedPlane()), { selectedKnowledgeIds: ["knowledge-1", "knowledge-2"] });
    expect(result.patch).toEqual({ knowledge: { selected_knowledge_ids: ["knowledge-1", "knowledge-2"] } });
    expect(result.desiredState.knowledge.context_policy).toEqual(storedPlane().knowledge.context_policy);
    expect(result.desiredState.skills).toEqual(storedPlane().skills);
  });

  it("a switched-off feature is removed", () => {
    const result = save(openEditor(storedPlane()), { knowledgeEnabled: false });
    expect(result.patch).toEqual({ knowledge: null });
    expect(result.desiredState.knowledge).toBeUndefined();
    expect(result.desiredState.skills).toEqual(storedPlane().skills);
  });

  it("program skills switched off keep the release runner image", () => {
    const stored = storedPlane();
    stored.skills.programs.runner_image = "registry.example/naim/skill-runner:abc123";
    const off = save(openEditor(stored), { programsEnabled: false });
    expect(off.patch).toEqual({ skills: { programs: { enabled: false } } });
    expect(off.desiredState.skills.programs.runner_image).toBe("registry.example/naim/skill-runner:abc123");
    const on = save(openEditor(off.desiredState), { programsEnabled: true });
    expect(on.patch).toEqual({ skills: { programs: { enabled: true } } });
    expect(on.desiredState.skills.programs.runner_image).toBe("registry.example/naim/skill-runner:abc123");
  });

  it("a switched-on feature gets the form values", () => {
    const result = save(openEditor(storedPlane()), { browsingEnabled: true });
    expect(Object.keys(result.patch)).toEqual(["webgateway"]);
    expect(result.desiredState.webgateway.enabled).toBe(true);
    expect(result.desiredState.webgateway.policy.max_search_results).toBeGreaterThan(0);
  });

  it("a form value that is not set removes the field in the patch and in the preview", () => {
    const result = save(openEditor(storedPlane()), { defaultResponseLanguage: undefined });
    expect(result.patch).toEqual({ interaction: { default_response_language: null } });
    expect(JSON.parse(JSON.stringify(result.patch))).toEqual(result.patch);
    expect(result.desiredState.interaction).not.toHaveProperty("default_response_language");
  });

  it("a change in a form object that the stored state does not have adds the whole object", () => {
    const result = save(openEditor(storedPlane()), { modelWritebackTargetNodeName: "node-c" });
    expect(result.patch).toEqual({
      model: { materialization: { writeback: { enabled: true, if_missing: true, target_node_name: "node-c" } } },
    });
    expect(result.desiredState.model.materialization.keep_source).toBe(true);
  });
});

describe("applyMergePatch", () => {
  it("applies a JSON merge patch like RFC 7386", () => {
    const target = { a: { b: 1, c: [1, 2] }, d: "x" };
    expect(applyMergePatch(target, { a: { b: null, c: [3] }, e: { f: 1 } })).toEqual({
      a: { c: [3] },
      d: "x",
      e: { f: 1 },
    });
    expect(target).toEqual({ a: { b: 1, c: [1, 2] }, d: "x" });
    expect(applyMergePatch({ a: "text" }, { a: { b: 1 } })).toEqual({ a: { b: 1 } });
  });
});

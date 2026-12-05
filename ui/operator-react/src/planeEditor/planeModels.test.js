import { describe, expect, it } from "vitest";
import { buildDesiredStateV2FromForm } from "./desiredState.js";
import { buildPlaneFormStateFromDesiredStateV2 } from "./formState.js";
import {
  applyLibraryModelToPlaneModel,
  assignProfileModel,
  newPlaneModelEntry,
  planeModelFields,
  planeModelNames,
  updatePlaneModelEntry,
  validatePlaneModels,
} from "./planeModels.js";

const libraryItem = {
  name: "Inkling-2-Mini-Uncensored",
  model_id: "OpenUncensored/Inkling-2-Mini-Uncensored",
  path: "/mnt/demo-volume/naim/storage/model-directory/OpenUncensored/Inkling-2-Mini-Uncensored",
};

function plannerEntry() {
  let entry = newPlaneModelEntry({ executionNode: "buildhost", workerGpuDevice: "0" });
  entry = applyLibraryModelToPlaneModel(entry, libraryItem);
  entry = updatePlaneModelEntry(entry, "name", "planner");
  entry = updatePlaneModelEntry(entry, "servedModelName", "sampleapp-planner");
  entry = updatePlaneModelEntry(entry, "gpuMemoryUtilization", "0.42");
  return entry;
}

describe("plane models", () => {
  it("builds an entry that shares the GPU of the primary model", () => {
    const entry = plannerEntry();
    expect(entry.worker).toEqual({ gpu_device: "0" });
    expect(entry.placement).toBeUndefined();
    expect(entry.resources.worker).toEqual({ share_mode: "shared", gpu_fraction: 0.45 });
    expect(entry.runtime).toEqual({ gpu_memory_utilization: 0.42 });
    expect(entry.model.source.path).toBe(libraryItem.path);
    expect(planeModelFields(entry)).toMatchObject({
      name: "planner",
      servedModelName: "sampleapp-planner",
      gpuDevice: "0",
      gpuMemoryUtilization: 0.42,
    });
  });

  it("removes a runtime override that is cleared", () => {
    const entry = updatePlaneModelEntry(plannerEntry(), "gpuMemoryUtilization", "");
    expect(entry.runtime).toBeUndefined();
  });

  it("assigns profiles to models", () => {
    let profiles = { action: { max_prompt_tokens: 4096 }, analysis: { model: "planner" } };
    profiles = assignProfileModel(profiles, "action", "planner");
    profiles = assignProfileModel(profiles, "analysis", "primary");
    expect(profiles.action).toEqual({ max_prompt_tokens: 4096, model: "planner" });
    expect(profiles.analysis).toEqual({});
  });

  it("validates names, models and profile references", () => {
    const form = {
      planeMode: "llm",
      planeName: "sampleapp-demo-shared",
      models: [plannerEntry(), { ...plannerEntry() }],
      interactionProfiles: { action: { model: "missing" } },
    };
    const errors = validatePlaneModels(form);
    expect(errors.some((item) => item.includes('Model name "planner" must be unique'))).toBe(true);
    expect(errors.some((item) => item.includes('unknown model "missing"'))).toBe(true);
    expect(validatePlaneModels({ ...form, models: [plannerEntry()], interactionProfiles: {} })).toEqual([]);
    expect(planeModelNames({ models: [plannerEntry()] })).toEqual(["primary", "planner"]);
  });

  it("keeps models and profiles through the form", () => {
    const desired = {
      version: 2,
      plane_name: "sampleapp-demo-shared",
      plane_mode: "llm",
      model: { source: { type: "library", ref: "m", path: "/m" }, served_model_name: "sampleapp-classifier" },
      runtime: { engine: "vllm", workers: 1 },
      models: [plannerEntry()],
      interaction: { profiles: { action: { model: "planner", max_prompt_tokens: 4096 } } },
    };
    const form = buildPlaneFormStateFromDesiredStateV2(desired);
    const rebuilt = buildDesiredStateV2FromForm(form);
    expect(rebuilt.models).toEqual(desired.models);
    expect(rebuilt.interaction.profiles).toEqual(desired.interaction.profiles);
  });
});

describe("worker GPU devices", () => {
  const base = {
    version: 2,
    plane_name: "gpu-list",
    plane_mode: "llm",
    placement: { execution_node: "buildhost" },
    model: {
      source: { type: "local", path: "/models/qwen" },
      materialization: { mode: "reference", local_path: "/models/qwen" },
      served_model_name: "qwen",
    },
    runtime: { engine: "vllm", workers: 2, tensor_parallel_size: 2, distributed_backend: "mp" },
    app: { enabled: false },
  };

  it("keeps one GPU for each worker", () => {
    const form = buildPlaneFormStateFromDesiredStateV2({ ...base, worker: { gpu_devices: ["2", "3"] } });
    expect(form.workerGpuDevice).toBe("2, 3");
    const worker = buildDesiredStateV2FromForm(form).worker;
    expect(worker.gpu_devices).toEqual(["2", "3"]);
    expect(worker.gpu_device).toBeUndefined();
  });

  it("keeps one GPU for all workers", () => {
    const form = buildPlaneFormStateFromDesiredStateV2({ ...base, worker: { gpu_device: "1" } });
    const worker = buildDesiredStateV2FromForm(form).worker;
    expect(worker.gpu_device).toBe("1");
    expect(worker.gpu_devices).toBeUndefined();
  });
});

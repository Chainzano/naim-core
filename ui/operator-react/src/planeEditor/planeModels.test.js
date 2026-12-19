import { describe, expect, it } from "vitest";
import {
  assignProfileModel,
  newPlaneModelEntry,
  planeModelFields,
  planeModelNames,
  updatePlaneModelEntry,
  withAdditionalModel,
} from "./planeModels.js";

const template = {
  models: [{ name: "model-1", model: { source: { type: "library", path: "/models/inkling" }, served_model_name: "inkling" } }],
};

function plannerEntry() {
  let entry = newPlaneModelEntry({ worker: { gpu_device: "0" } });
  entry = withAdditionalModel(entry, template);
  expect(entry).toMatchObject({ worker: { gpu_device: "0" }, model: { served_model_name: "inkling" } });
  entry = updatePlaneModelEntry(entry, "name", "planner");
  entry = updatePlaneModelEntry(entry, "servedModelName", "sampleapp-planner");
  entry = updatePlaneModelEntry(entry, "gpuMemoryUtilization", "0.42");
  entry = withAdditionalModel(entry, template);
  return entry;
}

describe("plane models", () => {
  it("builds an entry that shares the GPU of the primary model", () => {
    const entry = plannerEntry();
    expect(entry.worker).toEqual({ gpu_device: "0" });
    expect(entry.placement).toBeUndefined();
    expect(entry.resources.worker).toEqual({ share_mode: "shared", gpu_fraction: 0.45 });
    expect(entry.runtime).toEqual({ gpu_memory_utilization: 0.42 });
    expect(entry.model.source.path).toBe("/models/inkling");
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

  it("names the models and gives a new entry a free name", () => {
    const plane = { models: [plannerEntry(), { name: "model-1" }], worker: { gpu_devices: ["2", "3"] } };
    expect(planeModelNames(plane)).toEqual(["primary", "planner", "model-1"]);
    expect(newPlaneModelEntry(plane)).toMatchObject({ name: "model-2", worker: { gpu_device: "2" } });
  });
});

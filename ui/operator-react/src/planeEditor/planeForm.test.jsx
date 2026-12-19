import { renderToStaticMarkup } from "react-dom/server";
import { describe, expect, it, vi } from "vitest";
import { EMPTY_PLANE_DIALOG } from "../app/constants.js";
import { PlaneEditor } from "../pages/PlaneEditorPage.jsx";
import { parseEnvText, renderEnvText } from "./formHelpers.js";
import { planes, planeSchema, planeTemplates } from "./planeContract.testdata.js";
import { fieldTitle, messagePath, schemaErrors } from "./planeSchema.js";
import { PLANE_EDITOR_STEPS, sectionsOfStep, splitFields } from "./presentation.js";

const steps = PLANE_EDITOR_STEPS.map(([step]) => step);
const dialog = {
  ...EMPTY_PLANE_DIALOG, open: true, schema: planeSchema, templates: planeTemplates, state: planeTemplates.llm.desired_state_v2,
};

function render(changes = {}, step = "basics") {
  return renderToStaticMarkup(
    <PlaneEditor dialog={{ ...dialog, ...changes }} setDialog={() => {}} onStepChange={() => {}} step={step} />,
  );
}

describe("plane form", () => {
  it("shows each section of the schema in one step", () => {
    const sections = Object.keys(planeSchema.properties);
    const shown = steps.flatMap((step) => sectionsOfStep(step, sections));
    expect([...shown].sort()).toEqual([...sections].sort());
    expect(sectionsOfStep("advanced", [...sections, "later_section"])).toContain("later_section");
  });

  it("puts a field without an own place under More settings", () => {
    expect(splitFields(["runtime"], ["later_field", "engine"])).toEqual([["engine"], ["later_field"]]);
    expect(splitFields(["office", "roles", 0], ["later_field", "name"])).toEqual([["name"], ["later_field"]]);
  });

  it("opens each test plane in each step without an unsupported field", () => {
    const error = vi.spyOn(console, "error").mockImplementation(() => {});
    for (const plane of planes) {
      for (const step of steps) {
        const html = render({ mode: "edit", planeName: plane.plane_name, state: plane, storedState: plane }, step);
        expect(html).not.toMatch(/Unsupported field|Unknown field/);
      }
      expect(schemaErrors(plane, planeSchema)).toEqual([]);
    }
    expect(error).not.toHaveBeenCalled();
    error.mockRestore();
  });

  it("takes help texts and defaults from the schema", () => {
    const schema = structuredClone(planeSchema);
    schema.definitions.runtime.properties.max_model_len.description = "Text of the controller.";
    expect(render({ schema }, "model")).toContain("Text of the controller.");
    expect(render({}, "model")).toContain("Default: ");
  });

  it("shows a message of the server at its field and in its step", () => {
    const html = render({ serverErrors: ["desired-state v2 runtime.workers must be 1"], showValidation: true }, "model");
    expect(html.match(/runtime\.workers must be 1/g).length).toBeGreaterThanOrEqual(2);
    expect(html).toContain("Model and engine, has errors");
    expect(html).toContain('aria-invalid="true"');
  });

  it("shows a missing value as one clear message", () => {
    const state = structuredClone(planes[6]);
    delete state.model.served_model_name;
    state.resources.worker = { ...state.resources.worker, share_mode: "shared", gpu_fraction: 2 };
    const errors = schemaErrors(state, planeSchema);
    expect(errors).toContainEqual({ path: ["model", "served_model_name"], message: "This field is necessary." });
    expect(errors).toContainEqual({ path: ["resources", "worker", "gpu_fraction"], message: "must be <= 1" });
    expect(errors).toHaveLength(2);
  });

  it("shows one message and no fields for a controller without the schema", () => {
    const html = render({ schema: null, state: null, schemaMissing: true });
    expect(html).toContain("This controller does not give the schema of a plane");
    expect(html).not.toMatch(/<input|<textarea|Create plane/);
  });

  it("opens a plane with desired state v1 as JSON", () => {
    const html = render({ mode: "edit", planeName: "old", schema: null, state: null, text: "{}" });
    expect(html).toContain("desired state v1");
    expect(html).toContain("<textarea");
  });

  it("makes titles from the names of the fields", () => {
    expect(fieldTitle("max_model_len")).toBe("Max model len");
    expect(fieldTitle("gpu_memory_utilization")).toBe("GPU memory utilization");
    expect(fieldTitle("env")).toBe("Environment");
  });

  it("finds the field of a server message", () => {
    expect(messagePath("desired-state v2 runtime.kv_cache_dtype has an unsupported value", planeSchema)).toEqual(["runtime", "kv_cache_dtype"]);
    expect(messagePath("desired-state v2 apps[1].image is required", planeSchema)).toEqual(["apps", 1, "image"]);
    expect(messagePath("plane_name is required", planeSchema)).toEqual(["plane_name"]);
    expect(messagePath("the model is not ready", planeSchema)).toBeNull();
  });

  it("reads an environment with one NAME=value in each line", () => {
    expect(parseEnvText("A=1\n\nB = x=y \nno value")).toEqual({ A: "1", B: " x=y " });
    expect(renderEnvText(parseEnvText("A=1\nB=x=y"))).toBe("A=1\nB=x=y");
  });
});

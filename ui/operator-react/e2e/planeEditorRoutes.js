import { planeSchema, planeTemplates } from "../src/planeEditor/planeContract.testdata.js";

// The answers of the plane editor routes, from the files of the controller.
// `query` selects a model as in planes.template.
export function planeEditorPayload(path, query = new URLSearchParams()) {
  if (path === "/api/v1/plane-editor/schema") return planeSchema;
  const mode = path.match(/^\/api\/v1\/plane-editor\/templates\/(.+)$/)?.[1];
  if (!planeTemplates[mode]) return undefined;
  const template = structuredClone(planeTemplates[mode]);
  const model = (modelPath) => ({
    source: { type: "library", ref: modelPath, path: modelPath },
    materialization: { mode: "prepare_on_worker", local_path: modelPath },
    served_model_name: "fixture-model",
  });
  if (query.has("model")) template.desired_state_v2.model = model(query.get("model"));
  if (query.has("additional_model")) {
    template.desired_state_v2.models = [{ name: "model-1", model: model(query.get("additional_model")) }];
  }
  return template;
}

// A field of the plane form by its path in the desired state.
export function planeField(page, path) {
  return page.locator(`[id="plane_${path.replaceAll(".", "_")}"]`);
}

export async function openMoreSettings(page, section) {
  await page.getByLabel(`${section}: more settings`, { exact: true }).click();
}

export async function generatedPlane(page) {
  await page.getByRole("navigation", { name: "Plane editor steps" }).getByRole("button", { name: /^Advanced/ }).click();
  await page.getByText("Generated JSON", { exact: true }).click();
  return JSON.parse(await page.locator("#plane-editor-json").inputValue());
}

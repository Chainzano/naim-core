import { planeSchema, planeTemplates } from "../src/planeEditor/planeContract.testdata.js";

// The answers of the plane editor routes, from the files of the controller.
export function planeEditorPayload(path) {
  if (path === "/api/v1/plane-editor/schema") return planeSchema;
  const mode = path.match(/^\/api\/v1\/plane-editor\/templates\/(.+)$/)?.[1];
  return planeTemplates[mode];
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

import { describe, expect, it } from "vitest";
import { EMPTY_PLANE_DIALOG } from "../app/constants.js";
import { buildMergePatch, toRequestJson } from "./formPatch.js";
import { planes, planeSchema } from "./planeContract.testdata.js";
import { changePlane } from "./planeDialog.js";
import { withValue } from "./planeState.js";

function edit(storedState, change) {
  const dialog = { ...EMPTY_PLANE_DIALOG, mode: "edit", schema: planeSchema, templates: {}, state: storedState, storedState };
  return buildMergePatch(storedState, toRequestJson(changePlane(dialog, change).state));
}

describe("plane patch", () => {
  it.each(planes.map((plane, index) => [`${index} ${plane.plane_name}`, plane]))(
    "sends only the changed field of %s",
    (_name, plane) => {
      expect(edit(plane, (state) => state)).toEqual({});
      expect(edit(plane, (state) => ({ ...state, district: "edited" }))).toEqual({ district: "edited" });
      expect(edit(plane, (state) => withValue(state, ["runtime", "max_model_len"], 12345))).toEqual({
        runtime: { max_model_len: 12345 },
      });
    },
  );

  it("ignores the empty sections that the form library adds", () => {
    const plane = planes[0];
    expect(edit(plane, (state) => ({
      ...state,
      network: {},
      models: state.models.map((model) => ({ ...model, worker: {}, resources: { worker: {} } })),
    }))).toEqual({});
  });

  it("keeps fields that the schema does not know", () => {
    const plane = { ...planes[6], later_section: { value: 1 }, runtime: { ...planes[6].runtime, later_field: true } };
    expect(edit(plane, (state) => ({ ...state, district: "edited" }))).toEqual({ district: "edited" });
  });

  it("removes a cleared field and does not send empty sections", () => {
    const plane = { plane_name: "demo", district: "a", runtime: { engine: "vllm" }, hooks: {} };
    expect(edit(plane, ({ district: _district, ...state }) => ({ ...state, app: {}, skills: { factory_skill_ids: [] } }))).toEqual({
      district: null,
    });
  });

  it("sends a complete list without its empty rows", () => {
    expect(
      buildMergePatch(
        { placement: { worker_nodes: ["a"] } },
        toRequestJson({ placement: { worker_nodes: ["a", undefined, "b"] } }),
      ),
    ).toEqual({ placement: { worker_nodes: ["a", "b"] } });
  });
});

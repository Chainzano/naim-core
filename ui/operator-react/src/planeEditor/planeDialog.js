import { deepEquals } from "@rjsf/utils";
import { isPlainObject } from "./formPatch.js";
import { refusedPaths, resolveRef } from "./planeSchema.js";
import { planeFromTemplate, renamePlane, valueAt, withValue } from "./planeState.js";

// A change of one of these fields can make other values of the plane invalid.
const SWITCHES = ["engine", "plane_mode", "share_mode", "enabled"];

function switchValues(value, path = "") {
  return Object.entries(value || {}).flatMap(([key, item]) =>
    item && typeof item === "object"
      ? switchValues(item, `${path}.${key}`)
      : SWITCHES.includes(key) ? [`${path}.${key}=${item}`] : [],
  ).join();
}

// An empty list here has a meaning of its own: no effect is permitted.
const KEEP_EMPTY = "allowed_effects";

function isEmpty(value) {
  return Array.isArray(value) ? value.length === 0 : isPlainObject(value) && Object.keys(value).length === 0;
}

// The form library leaves undefined values and empty objects behind, and an
// object stays when the operator clears all its fields. Remove them if the
// stored plane does not have them empty. A field that the schema does not
// know and an entry of a map stay as they are. A stored section stays too, so
// that the operator can clear its last field and write another value.
function withoutEmptyValues(value, stored, field, schema) {
  const node = resolveRef(field, schema);
  if (Array.isArray(value)) {
    return value.map((item, index) => withoutEmptyValues(item, stored?.[index], node?.items, schema));
  }
  if (!isPlainObject(value) || !isPlainObject(node)) {
    return value;
  }
  const result = {};
  for (const [key, item] of Object.entries(value)) {
    if (item === undefined) {
      continue;
    }
    const known = node.properties?.[key];
    const next = withoutEmptyValues(item, stored?.[key], known ?? node.additionalProperties, schema);
    if (!known || !isEmpty(next) || key === KEEP_EMPTY || isEmpty(stored?.[key]) ||
        (field === schema && isPlainObject(next) && stored?.[key])) {
      result[key] = next;
    }
  }
  return result;
}

// Each mode keeps its own plane while the editor is open. Only the fields of
// the first step are common.
function changeMode(dialog, next) {
  const { modes, templates } = dialog;
  const mode = next.plane_mode || "llm";
  const saved = modes[mode]?.state;
  if (!saved) {
    return planeFromTemplate(next, templates[mode]);
  }
  const { plane_name, plane_mode, protected: isProtected, district, placement } = next;
  return renamePlane(
    { ...saved, plane_name, plane_mode, protected: isProtected, district, placement },
    saved.plane_name,
  );
}

// Puts the values aside that the new engine or switch does not permit, and
// takes them back when the operator returns.
function fitPlane(dialog, next) {
  const { schema, state, templates } = dialog;
  const engine = state.runtime?.engine;
  const nextEngine = next.runtime?.engine;
  let dropped = dialog.dropped;
  let plane = next;
  const drop = (path, onlyEngine) => {
    dropped = [...dropped, { onlyEngine, path, value: valueAt(plane, path) }];
    plane = withValue(plane, path, undefined);
  };
  if (engine !== nextEngine && plane.runtime?.distributed_backend) {
    // Each engine has its own backends.
    drop(["runtime", "distributed_backend"], engine);
  }
  for (const entry of dropped) {
    if ((entry.onlyEngine && entry.onlyEngine !== nextEngine) || valueAt(plane, entry.path) !== undefined) {
      continue;
    }
    const restored = withValue(plane, entry.path, entry.value);
    if (!refusedPaths(restored, schema).some((path) => path.join() === entry.path.join())) {
      plane = restored;
      dropped = dropped.filter((item) => item !== entry);
    }
  }
  if (engine !== nextEngine && nextEngine === "llama.cpp" && plane.infer?.replicas === undefined) {
    plane = withValue(plane, ["infer", "replicas"], templates.llm.desired_state_v2.infer.replicas);
  }
  // A value that the operator changed now, or that was wrong before, stays.
  // Its error shows at the field.
  const wrongBefore = refusedPaths(state, schema).map(String);
  for (const path of refusedPaths(plane, schema)) {
    if (!wrongBefore.includes(String(path)) && deepEquals(valueAt(plane, path), valueAt(state, path))) {
      drop(path);
    }
  }
  return { state: plane, dropped };
}

// The dialog after a change of the plane in the form.
export function changePlane(dialog, change) {
  const { mode, modes, schema, state, storedState } = dialog;
  let next = change(state);
  if (mode === "new" && next.plane_name !== state.plane_name) {
    next = renamePlane(next, state.plane_name);
  }
  const clean = (plane) => withoutEmptyValues(plane, storedState, schema, schema);
  const result = { ...dialog, serverErrors: [], warnings: [], error: "" };
  const oldMode = state.plane_mode || "llm";
  if ((next.plane_mode || "llm") !== oldMode) {
    return {
      ...result,
      state: clean(changeMode(dialog, next)),
      modes: { ...modes, [oldMode]: { state, dropped: dialog.dropped } },
      dropped: modes[next.plane_mode || "llm"]?.dropped || [],
    };
  }
  next = clean(next);
  if (switchValues(next) === switchValues(state)) {
    return { ...result, state: next };
  }
  const fitted = fitPlane(dialog, next);
  return { ...result, state: clean(fitted.state), dropped: fitted.dropped };
}

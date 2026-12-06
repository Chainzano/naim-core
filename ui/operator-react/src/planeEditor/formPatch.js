import { deepEquals } from "@rjsf/utils";
import { buildDesiredStateV2FromForm } from "./desiredState.js";

// The plane editor saves a stored plane as a JSON merge patch (RFC 7386):
// only the fields that the operator changed in the form go to the
// controller. The form does not show all desired-state fields, and it puts
// default values in place of some stored values. A full rebuild from the
// form would remove or reset these fields.

function isPlainObject(value) {
  return Boolean(value) && typeof value === "object" && !Array.isArray(value);
}

// The form output as the controller gets it: a key with an undefined value
// is not in the JSON body.
function buildFormJson(form) {
  return JSON.parse(JSON.stringify(buildDesiredStateV2FromForm(form)));
}

// The changes from `before` to `after`, as a merge patch for `stored`.
// `before` and `after` are form outputs. A key that the form removes gets
// null. A changed object goes in as a nested patch when `stored` has an
// object there, so stored fields that the form does not show stay.
export function buildMergePatch(stored, before, after) {
  const patch = {};
  const keys = new Set([...Object.keys(before), ...Object.keys(after)]);
  for (const key of keys) {
    if (!Object.hasOwn(after, key)) {
      patch[key] = null;
    } else if (!Object.hasOwn(before, key)) {
      patch[key] = after[key];
    } else if (!deepEquals(before[key], after[key])) {
      patch[key] =
        isPlainObject(before[key]) && isPlainObject(after[key]) && isPlainObject(stored?.[key])
          ? buildMergePatch(stored[key], before[key], after[key])
          : after[key];
    }
  }
  return patch;
}

// RFC 7386, the same merge that the controller does for PATCH.
export function applyMergePatch(target, patch) {
  if (!isPlainObject(patch)) {
    return structuredClone(patch);
  }
  const result = isPlainObject(target) ? structuredClone(target) : {};
  for (const [key, value] of Object.entries(patch)) {
    if (value === null) {
      delete result[key];
    } else {
      result[key] = applyMergePatch(result[key], value);
    }
  }
  return result;
}

// The dialog fields of a stored plane: the stored state and the form output
// when the editor opened. Later form output is compared with this output.
export function buildStoredPlaneDialogFields(storedState, form) {
  return {
    storedState,
    formBaseState: form ? buildFormJson(form) : null,
  };
}

export function hasStoredPlaneBase(dialog) {
  return isPlainObject(dialog?.storedState) && isPlainObject(dialog?.formBaseState);
}

export function buildPlaneFormPatch(dialog, form = dialog.form) {
  return buildMergePatch(dialog.storedState, dialog.formBaseState, buildFormJson(form));
}

// The desired state that a save makes: for a stored plane, the stored state
// with the form changes; for a new plane, the form output.
export function buildPlaneDialogDesiredState(dialog, form = dialog.form) {
  if (!hasStoredPlaneBase(dialog)) {
    return buildDesiredStateV2FromForm(form);
  }
  return applyMergePatch(dialog.storedState, buildPlaneFormPatch(dialog, form));
}

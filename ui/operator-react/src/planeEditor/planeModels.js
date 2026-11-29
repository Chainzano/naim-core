// Additional plane models (desired-state v2 `models`). The top-level model is
// the primary model; each entry becomes a member plane `<plane>--<name>`.

export const PRIMARY_MODEL_NAME = "primary";
const MODEL_NAME_PATTERN = /^[a-z0-9][a-z0-9-]{0,23}$/;

// The entry fields the operator edits in the form.
export function planeModelFields(entry) {
  const assignment = entry?.worker?.assignments?.[0] || {};
  const workerResources = entry?.resources?.worker || {};
  return {
    name: entry?.name || "",
    servedModelName: entry?.model?.served_model_name || "",
    modelPath: entry?.model?.source?.path || "",
    node: assignment.node || "",
    gpuDevice: assignment.gpu_device || "",
    gpuFraction: workerResources.gpu_fraction ?? "",
    memoryCapMb: workerResources.memory_cap_mb ?? "",
    gpuMemoryUtilization: entry?.runtime?.gpu_memory_utilization ?? "",
    maxModelLen: entry?.runtime?.max_model_len ?? "",
  };
}

function numberOrUndefined(value) {
  if (value === "" || value === null || value === undefined) return undefined;
  const parsed = Number(value);
  return Number.isFinite(parsed) ? parsed : undefined;
}

function withoutUndefined(value) {
  return Object.fromEntries(Object.entries(value).filter(([, item]) => item !== undefined));
}

// Returns the entry with one edited field. Fields that the form does not edit
// stay as they are.
export function updatePlaneModelEntry(entry, field, value) {
  const next = structuredClone(entry || {});
  const assignment = next.worker?.assignments?.[0] || {};
  switch (field) {
    case "name":
      next.name = String(value).trim();
      break;
    case "servedModelName":
      next.model = { ...(next.model || {}), served_model_name: String(value).trim() };
      break;
    case "node":
    case "gpuDevice":
      next.worker = {
        ...(next.worker || {}),
        assignments: [
          {
            ...assignment,
            [field === "node" ? "node" : "gpu_device"]: String(value).trim(),
          },
        ],
      };
      break;
    case "gpuFraction":
    case "memoryCapMb": {
      const key = field === "gpuFraction" ? "gpu_fraction" : "memory_cap_mb";
      next.resources = {
        worker: withoutUndefined({
          share_mode: "shared",
          ...(next.resources?.worker || {}),
          [key]: numberOrUndefined(value),
        }),
      };
      break;
    }
    case "gpuMemoryUtilization":
    case "maxModelLen": {
      const key = field === "gpuMemoryUtilization" ? "gpu_memory_utilization" : "max_model_len";
      next.runtime = withoutUndefined({ ...(next.runtime || {}), [key]: numberOrUndefined(value) });
      if (Object.keys(next.runtime).length === 0) delete next.runtime;
      break;
    }
    default:
      throw new Error(`unknown plane model field ${field}`);
  }
  return next;
}

// Returns the entry with a Model Library item as its model.
export function applyLibraryModelToPlaneModel(entry, item) {
  const path = item?.path || "";
  const fallbackName = (item?.name || path.split("/").pop() || "model")
    .replace(/\s+/g, "-")
    .toLowerCase();
  return {
    ...entry,
    model: {
      source: { type: "library", ref: item?.model_id || item?.name || path, path },
      materialization: { mode: "reference", local_path: path },
      served_model_name: entry?.model?.served_model_name || fallbackName,
    },
  };
}

// A new entry on the GPU of the primary model, sharing it.
export function newPlaneModelEntry(form) {
  const names = new Set((form.models || []).map((item) => item?.name));
  let index = 1;
  while (names.has(`model-${index}`)) index += 1;
  const primaryAssignment = (form.workerAssignments || [])[0] || {};
  return {
    name: `model-${index}`,
    model: { served_model_name: "" },
    worker: {
      assignments: [
        {
          node: primaryAssignment.node || form.executionNode || "",
          gpu_device: primaryAssignment.gpuDevice || "0",
        },
      ],
    },
    resources: { worker: { share_mode: "shared", gpu_fraction: 0.45 } },
  };
}

export function planeModelNames(form) {
  return [PRIMARY_MODEL_NAME, ...(form.models || []).map((item) => item?.name).filter(Boolean)];
}

// Returns the profiles with one profile assigned to a model. The primary model
// clears the field.
export function assignProfileModel(profiles, profileName, modelName) {
  const next = structuredClone(profiles || {});
  const profile = { ...(next[profileName] || {}) };
  if (!modelName || modelName === PRIMARY_MODEL_NAME) delete profile.model;
  else profile.model = modelName;
  next[profileName] = profile;
  return next;
}

// Validation messages of the models and of the profile model references.
export function validatePlaneModels(form) {
  const errors = [];
  const models = Array.isArray(form.models) ? form.models : [];
  if (models.length === 0) {
    return errors;
  }
  if (form.planeMode !== "llm") {
    errors.push("Additional models need an LLM plane.");
  }
  if (models.length > 8) {
    errors.push("A plane can have at most eight additional models.");
  }
  const seen = new Set([PRIMARY_MODEL_NAME]);
  for (const entry of models) {
    const name = entry?.name || "";
    if (!MODEL_NAME_PATTERN.test(name) || seen.has(name)) {
      errors.push(
        `Model name "${name}" must be unique, not "primary", and use a-z, 0-9 and "-" (at most 24 characters).`,
      );
    }
    seen.add(name);
    if (!entry?.model?.source?.path) {
      errors.push(`Model "${name}" needs a model from the Model Library.`);
    }
    if (!entry?.model?.served_model_name) {
      errors.push(`Model "${name}" needs a served model name.`);
    }
    if (`${form.planeName || ""}--${name}`.length > 63) {
      errors.push(`Model "${name}": the member plane name is longer than 63 characters.`);
    }
  }
  for (const [profileName, profile] of Object.entries(form.interactionProfiles || {})) {
    if (profile?.model && !seen.has(profile.model)) {
      errors.push(`Profile "${profileName}" uses the unknown model "${profile.model}".`);
    }
  }
  return errors;
}

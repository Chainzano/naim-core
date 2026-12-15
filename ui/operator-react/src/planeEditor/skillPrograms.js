import { PROGRAM_BINDING_EFFECTS } from "../app/planeView.js";

// skills.programs.model_authoring: the model may create program skills. A
// model-created skill gets the binding effects that it declares and that
// this policy allows.
export const DEFAULT_MODEL_AUTHORING_EFFECTS = ["read", "device"];
// The completion tokens of one model call of a background creation job. The
// editor has no field for it; it keeps a value that the plane has.
export const DEFAULT_MODEL_AUTHORING_CALL_TOKENS = 8192;

function customCallTokens(form) {
  const tokens = form.modelAuthoringMaxCallTokens;
  return Number.isInteger(tokens) && tokens !== DEFAULT_MODEL_AUTHORING_CALL_TOKENS ? tokens : null;
}

export function normalizeModelAuthoringEffects(value) {
  const allowed = new Set(Array.isArray(value) ? value : []);
  return PROGRAM_BINDING_EFFECTS.map((effect) => effect.value).filter((effect) => allowed.has(effect));
}

function isDefaultAuthoring(form) {
  const effects = normalizeModelAuthoringEffects(form.modelAuthoringEffects);
  const defaults = normalizeModelAuthoringEffects(DEFAULT_MODEL_AUTHORING_EFFECTS);
  return form.modelAuthoringEnabled !== false &&
    customCallTokens(form) === null &&
    effects.length === defaults.length &&
    effects.every((effect, index) => effect === defaults[index]);
}

// skills.programs.runner_image: the skill runner image. The release refresh
// sets it; the editor has no field for it and keeps the value of the plane.
function runnerImage(form) {
  const image = form.programsRunnerImage;
  return typeof image === "string" && image ? image : null;
}

// The desired-state skills.programs object of the form, or null. Like the
// controller projection, the default model authoring is not written, and a
// changed model authoring and a runner image are kept also while program
// skills are off.
export function buildSkillProgramsState(form) {
  const enabled = Boolean(form.programsEnabled);
  const image = runnerImage(form);
  const programs = { enabled };
  if (image !== null) programs.runner_image = image;
  if (isDefaultAuthoring(form)) return enabled || image !== null ? programs : null;
  const modelAuthoring = {
    enabled: form.modelAuthoringEnabled !== false,
    allowed_effects: normalizeModelAuthoringEffects(form.modelAuthoringEffects),
  };
  const callTokens = customCallTokens(form);
  if (callTokens !== null) modelAuthoring.max_call_tokens = callTokens;
  return { ...programs, model_authoring: modelAuthoring };
}

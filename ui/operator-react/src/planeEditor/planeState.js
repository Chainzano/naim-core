import { deriveServedModelName, deriveServerName, deriveVllmTunedConfigFolder } from "./formHelpers.js";

// The plane editor edits the desired state itself. This file has the steps
// that the schema of the controller cannot give: names that follow the plane
// name, and where the values of a template go.

export function isDesiredStateV2(value) {
  return Boolean(value) && typeof value === "object" && Number(value.version || 0) === 2;
}

export function valueAt(state, path) {
  return path.reduce((value, key) => value?.[key], state);
}

// Returns the state with one value. An undefined value removes the key.
export function withValue(state, path, value) {
  const [key, ...rest] = path;
  const copy = Array.isArray(state) ? [...state] : { ...state };
  const next = rest.length > 0 ? withValue(copy[key] ?? {}, rest, value) : value;
  if (next === undefined) {
    delete copy[key];
  } else {
    copy[key] = next;
  }
  return copy;
}

// The names that the editor makes from the plane name.
export const DERIVED_NAMES = [
  { path: ["model", "served_model_name"], derive: deriveServedModelName },
  { path: ["network", "server_name"], derive: deriveServerName },
  { path: ["runtime", "vllm_tuned_config_folder"], derive: deriveVllmTunedConfigFolder },
];

// A derived name follows the plane name until the operator writes another one.
export function renamePlane(state, previousName) {
  return DERIVED_NAMES.reduce(
    (next, { path, derive }) =>
      valueAt(next, path) === derive(previousName)
        ? withValue(next, path, derive(next.plane_name))
        : next,
    state,
  );
}

export function newPlaneState(template, executionNode, storageNode) {
  return withValue(
    withValue(template.desired_state_v2, ["placement", "execution_node"], executionNode),
    ["model", "materialization", "source_node_name"],
    storageNode,
  );
}

const LLM_SECTIONS = ["model", "models", "infer", "interaction", "skills", "webgateway", "browsing", "knowledge", "office"];

// The plane in a mode that it did not have before: the engine and the missing
// sections come from the template. A compute plane has no sections of a model.
export function planeFromTemplate(state, template) {
  const start = renamePlane(
    // The common fields of the first step stay as the operator has them.
    { ...template.desired_state_v2, protected: undefined, placement: undefined, plane_name: state.plane_name },
    template.desired_state_v2.plane_name,
  );
  const next = { ...start, ...state, runtime: start.runtime };
  if (next.plane_mode === "compute") {
    for (const section of LLM_SECTIONS) {
      delete next[section];
    }
    const secured = next.features?.secured_connection;
    next.features = secured && { secured_connection: secured };
  }
  return next;
}

// Returns the state with the plane model of `template`. The engine stays, if
// the model does not need another engine than the template of a new plane.
export function withPlaneModel(state, template, newPlane) {
  const { engine } = template.runtime;
  return {
    ...state,
    runtime: { ...state.runtime, ...(engine === newPlane.runtime.engine ? {} : { engine }) },
    model: {
      ...state.model,
      source: { ...state.model?.source, url: undefined, urls: undefined, ...template.model.source },
      materialization: {
        ...state.model?.materialization,
        source_format: undefined,
        source_node_name: undefined,
        ...template.model.materialization,
      },
    },
  };
}

const VOICE_RESOURCES = {
  voice_listener: ["voice_module", "voice_listener"],
  voice_maker: ["voice_maker"],
};

// Returns the state with the model of a voice service of `template`, and with
// the resources of the service if the plane has none.
export function withVoiceModel(state, feature, template) {
  const names = VOICE_RESOURCES[feature];
  const own = state.features?.[feature];
  const hasResources = names.some((key) => state.resources?.[key]);
  return {
    ...state,
    features: {
      ...state.features,
      [feature]: { ...own, model: { ...own?.model, ...template.features[feature].model } },
    },
    resources: {
      ...state.resources,
      ...(hasResources ? {} : { [names[0]]: template.resources[names[0]] }),
    },
  };
}

// One application moves to the list when the plane gets a second one.
export function addApplication(state) {
  const { app, ...rest } = state;
  const apps = state.apps || (app && app.enabled !== false ? [{ ...app, primary: true }] : []);
  return { ...rest, apps: [...apps, { name: `app-${apps.length + 1}`, enabled: true }] };
}

import { deriveServedModelName, deriveServerName, deriveVllmTunedConfigFolder, inferModelFormat, inferModelQuantization, whisperModelMountPath } from "./formHelpers.js";

// The plane editor edits the desired state itself. This file has the steps
// that the schema of the controller cannot give: names that follow the plane
// name, and the values of a Model Library item.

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

function libraryRef(item, fallback) {
  return item?.model_id || item?.name || item?.path || fallback;
}

// Returns the state with a Model Library item as the plane model.
export function applyLibraryModel(state, item) {
  const sourceFormat = inferModelFormat(item);
  const quantization = inferModelQuantization(item);
  // A model directory (safetensors, FP8) is served by vLLM as it is;
  // only GGUF and other files go through llama.cpp.
  const modelDirectory = sourceFormat === "model-directory";
  return {
    ...state,
    runtime: { ...state.runtime, ...(modelDirectory ? { engine: "vllm" } : {}) },
    model: {
      ...state.model,
      source: {
        ...state.model?.source,
        type: "library",
        ref: libraryRef(item, ""),
        path: item?.path || "",
        url: undefined,
        urls: undefined,
      },
      materialization: {
        ...state.model?.materialization,
        mode: "prepare_on_worker",
        local_path: item?.path || undefined,
        source_node_name: item?.node_name || undefined,
        source_paths: Array.isArray(item?.paths) ? item.paths : [],
        source_format: sourceFormat || undefined,
        source_quantization: quantization,
        desired_output_format: modelDirectory ? "model-directory" : "gguf",
        quantization,
        keep_source: false,
        writeback: { enabled: true, if_missing: true, target_node_name: item?.node_name || undefined },
      },
    },
  };
}

// The voice services run on the CPU when the plane has no resources for them.
const VOICE_SERVICES = {
  voice_listener: { resources: ["voice_module", "voice_listener"], name: "whisper", mountPath: whisperModelMountPath },
  voice_maker: { resources: ["voice_maker"], name: "qwen3-tts", mountPath: () => "/models/qwen3-tts" },
};

// Returns the state with a Model Library item as the model of a voice service.
export function applyVoiceModel(state, feature, item) {
  const { resources: names, name, mountPath } = VOICE_SERVICES[feature];
  const features = { ...state.features };
  features[feature] = {
    ...features[feature],
    model: {
      ...features[feature]?.model,
      name: libraryRef(item, name),
      source: {
        type: "library",
        path: item?.path || "",
        node: item?.node_name || undefined,
        paths: Array.isArray(item?.paths) && item.paths.length > 0 ? item.paths : undefined,
      },
      mount_path: mountPath(item),
    },
  };
  const hasResources = names.some((key) => state.resources?.[key]);
  return {
    ...state,
    features,
    resources: { ...state.resources, ...(hasResources ? {} : { [names[0]]: { gpu_enabled: true } }) },
  };
}

// One application moves to the list when the plane gets a second one.
export function addApplication(state) {
  const { app, ...rest } = state;
  const apps = state.apps || (app && app.enabled !== false ? [{ ...app, primary: true }] : []);
  return { ...rest, apps: [...apps, { name: `app-${apps.length + 1}`, enabled: true }] };
}

// Advice that is not an error for the server.
export function planeHints(state) {
  const hints = [];
  const runtime = state.runtime || {};
  if (runtime.engine === "vllm" && String(runtime.quantization || "").includes("fp8") && !runtime.vllm_tuned_config_folder) {
    hints.push("A vLLM FP8 MoE plane should use a tuned config folder that was made on the target GPU.");
  }
  if (state.knowledge?.enabled && !state.knowledge.selected_knowledge_ids?.length) {
    hints.push("Knowledge is on, but no record is selected.");
  }
  if (state.apps && !state.apps.some((app) => app?.primary && app.enabled !== false)) {
    hints.push("The plane has more applications, but no primary application that runs.");
  }
  for (const app of state.apps || (state.app ? [state.app] : [])) {
    if (app && app.enabled !== false && !app.start) {
      hints.push(`Application ${app.name || "app"} has no start command. The container uses the command of its image.`);
    }
  }
  if (state.plane_mode === "compute" && (!state.worker?.image || !state.worker?.start)) {
    hints.push("A compute plane usually needs a worker image and a worker start command.");
  }
  return hints;
}

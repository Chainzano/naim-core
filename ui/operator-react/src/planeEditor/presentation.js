// The presentation of the plane form: steps, order, titles and special
// controls. Rules, help texts, defaults and limits come from the schema of
// the controller. A field that is not named here still appears: its section
// shows it under "More settings".

export const PLANE_EDITOR_STEPS = [
  ["basics", "Basics", "Name, mode and nodes"],
  ["model", "Model and engine", "Runtime and model source"],
  ["features", "Features", "Skills, knowledge, browsing, voice"],
  ["advanced", "Advanced", "Containers, network, applications, hooks"],
];

const STEP_SECTIONS = {
  basics: ["plane_name", "plane_mode", "placement", "protected", "district", "parent_plane"],
  model: ["model", "runtime", "worker", "resources", "models"],
  features: ["skills", "webgateway", "browsing", "knowledge", "features", "interaction", "office"],
};

export function stepOfSection(section) {
  return Object.keys(STEP_SECTIONS).find((step) => STEP_SECTIONS[step].includes(section)) || "advanced";
}

// The sections of a step in their order. A section that the schema gets later
// comes last in the Advanced step.
export function sectionsOfStep(step, sections) {
  const order = STEP_SECTIONS[step] || ["infer", "network", "app", "apps", "hooks"];
  return sections
    .filter((section) => stepOfSection(section) === step)
    .sort((left, right) => ((order.indexOf(left) + 100) % 100) - ((order.indexOf(right) + 100) % 100));
}

// Sections of one model. A compute plane does not have them.
const LLM_ONLY = ["model", "models", "infer", "interaction", "skills", "webgateway", "knowledge", "office"];

// The fields that are visible first, by the path in the schema. The others
// are under "More settings". An object without an entry shows all its fields.
const PRIMARY = {
  placement: ["execution_node"],
  model: ["source", "served_model_name"],
  "model.materialization": ["mode", "source_node_name", "quantization"],
  runtime: ["engine", "gpu_backend", "workers", "distributed_backend", "max_model_len", "max_num_seqs", "gpu_memory_utilization", "reasoning_parser", "tool_call_parser"],
  worker: ["gpu_device", "gpu_devices", "image", "start"],
  resources: ["worker", "shared_disk_gb"],
  infer: ["replicas", "image"],
  network: ["gateway_port", "inference_port", "server_name"],
  app: ["image", "start", "publish", "env", "storage"],
  "apps.*": ["name", "primary", "image", "start", "publish", "env", "storage"],
  skills: ["factory_skill_ids", "programs"],
  webgateway: ["policy"],
  "webgateway.policy": ["browser_session_enabled", "rendered_browser_enabled", "login_enabled", "max_search_results", "max_fetch_bytes", "max_browser_sessions", "browser_session_idle_timeout_seconds"],
  knowledge: ["selected_knowledge_ids"],
  "features.maglev_service": ["model_base_url"],
  "features.turboquant": ["cache_type_k", "cache_type_v"],
  "features.context_compression": [],
  "features.voice_listener": ["model", "wake_phrase", "language"],
  "features.voice_listener.model": ["source", "mount_path"],
  "features.voice_maker": ["model", "language", "voice_profile", "prewarm"],
  "features.voice_maker.model": ["source", "mount_path"],
  interaction: ["system_prompt", "default_response_language", "follow_user_language", "response_streaming_enabled", "thinking_enabled", "action_explanations_enabled", "reasoning_summaries_enabled", "response_protocol", "response_skill_id", "reasoning"],
  office: ["limits", "roles", "agents"],
  "office.limits": ["max_agents", "max_active_workers"],
  "office.roles.*": ["name", "priority", "agents", "prompt"],
};

// The path of a field in the schema: list rows and named entries are "*".
export function schemaKey(path) {
  return path
    .map((key, index) => (typeof key === "number" || path[index - 1] === "profiles" ? "*" : key))
    .join(".");
}

// Returns [visible first, under "More settings"].
export function splitFields(path, names) {
  const primary = PRIMARY[schemaKey(path)];
  if (!primary) {
    return [names, []];
  }
  return [primary.filter((name) => names.includes(name)), names.filter((name) => !primary.includes(name))];
}

// A field that has no use in this state of the plane.
export function isHidden(path, name, value, parent, plane) {
  const set = value !== undefined;
  if (path.length === 0) {
    switch (name) {
      case "version":
        return true;
      case "app":
        return Boolean(plane.apps);
      case "apps":
      case "parent_plane":
      case "browsing":
        return !set;
      case "webgateway":
        return plane.plane_mode === "compute" || Boolean(plane.browsing);
      default:
        return plane.plane_mode === "compute" && LLM_ONLY.includes(name) && !set;
    }
  }
  if (path.length === 1 && path[0] === "features") {
    return plane.plane_mode === "compute" && name !== "secured_connection" && !set;
  }
  if (name === "distributed_backend") {
    return !set && parent?.engine !== "vllm";
  }
  if (path.join(".") === "model.source" && (name === "url" || name === "urls")) {
    return !set && parent?.type !== "url";
  }
  if (path.at(-1) === "start") {
    return (name === "command" && parent?.type === "script") || (name === "script_ref" && parent?.type !== "script");
  }
  return false;
}

// Fields that the operator sets also when the engine permits only one value.
export const SINGLE_CHOICES = ["method"];

// Titles that the name of the field does not give.
export const FIELD_TITLES = {
  app: "Application",
  apps: "Applications",
  webgateway: "Isolated Browsing",
  browsing: "Isolated Browsing (old name)",
  knowledge: "Knowledge Base",
  models: "Additional models",
  infer: "Inference service",
  protected: "Skip knowledge merge",
  turboquant: "TurboQuant",
  env: "Environment",
  publish: "Ports",
  ref: "Model ref",
  programs: "Program skills",
  model_authoring: "Model creates skills",
  allowed_effects: "Effects of model skills",
  office: "Agent office",
  distributed_backend: "Backend",
  engine: "Engine",
  sha256: "SHA-256",
  shared_disk_gb: "Shared disk, GB",
  size_gb: "Size, GB",
  memory_cap_mb: "GPU memory cap, MB",
};

export const TITLE_WORDS = {
  api: "API", asr: "ASR", cef: "CEF", cpu: "CPU", fp8: "FP8", gb: "GB", gdn: "GDN", gpu: "GPU", gpus: "GPUs",
  id: "ID", ids: "IDs", ip: "IP", kv: "KV", lb: "load balancing", llama: "llama.cpp", mb: "MB", moe: "MoE",
  ms: "ms", ssh: "SSH", ttl: "TTL", url: "URL", urls: "URLs", vllm: "vLLM",
};

const environment = { "ui:field": "Environment" };
const start = { type: { "ui:widget": "Examples" } };
const node = { "ui:widget": "NodeName" };
const multiline = { "ui:widget": "textarea", "ui:options": { rows: 4 } };
const container = { env: environment, start };
const application = { ...container, models: { items: { source: { node } } } };
const prompts = {
  env: environment,
  system_prompt: multiline,
  analysis_system_prompt: multiline,
  default_response_language: { "ui:widget": "Language" },
  response_skill_id: { "ui:widget": "ResponseSkill" },
};

export const PLANE_UI_SCHEMA = {
  "ui:submitButtonOptions": { norender: true },
  "ui:globalOptions": { orderable: false },
  placement: {
    execution_node: node,
    worker_nodes: { items: node },
    services: { app: node, skills: node, office: node },
    app_host: { password: { "ui:widget": "password" } },
  },
  model: {
    source: { type: { "ui:widget": "Examples" } },
    served_model_name: { "ui:widget": "DerivedName" },
    materialization: {
      mode: { "ui:widget": "Examples" },
      quantization: { "ui:widget": "Quantization" },
      source_node_name: node,
      writeback: { target_node_name: node },
    },
  },
  models: { "ui:field": "PlaneModels" },
  runtime: {
    compilation_config: { "ui:field": "JsonObject" },
    engine: { "ui:widget": "Examples" },
    distributed_backend: { "ui:widget": "Examples" },
    vllm_tuned_config_folder: { "ui:widget": "DerivedName" },
  },
  worker: { ...container, gpu_device: { "ui:widget": "GpuDevice" }, gpu_devices: { items: { "ui:widget": "GpuDevice" } } },
  infer: container,
  network: { server_name: { "ui:widget": "DerivedName" } },
  app: application,
  apps: { items: application },
  features: {
    secured_connection: { user_ids: { "ui:field": "Users" } },
    voice_listener: { ...container, model: { source: { node } } },
    voice_maker: { ...container, model: { source: { node } } },
  },
  skills: {
    ...container,
    factory_skill_ids: { "ui:field": "FactorySkills" },
    programs: { model_authoring: { allowed_effects: { "ui:field": "Effects" } } },
  },
  webgateway: container,
  browsing: container,
  knowledge: { selected_knowledge_ids: { "ui:field": "KnowledgeRecords" } },
  interaction: { ...prompts, profiles: { additionalProperties: prompts } },
  office: {
    orchestrator: { prompt: multiline },
    roles: { items: { prompt: multiline } },
    tools: { additionalProperties: { parameters: { "ui:field": "JsonObject" } } },
    agents: { items: { role: { "ui:widget": "OfficeRole" }, text: multiline } },
  },
};

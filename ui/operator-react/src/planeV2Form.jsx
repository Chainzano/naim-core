import React, { useState } from "react";
import {
  buildSkillsFactoryGroupTree,
  collectSkillsFactoryTreePaths,
  collectGroupSkillIds,
  filterPlaneSelectableSkills,
  formatSkillGroupPath,
} from "./skillsFactory.js";
import {
  MODEL_LIBRARY_QUANTIZATION_FILTERS,
  normalizeModelLibraryItemQuantization,
  canAutomaticallySelectModel,
} from "./modelLibrary.js";
import { KnowledgeBaseSelectorModal } from "./KnowledgeBaseSelectorModal.jsx";

const DEFAULT_SUPPORTED_RESPONSE_LANGUAGES = ["en", "de", "uk", "ru"];
const TURBOQUANT_DEFAULT_CACHE_TYPE_K = "turbo4";
const TURBOQUANT_DEFAULT_CACHE_TYPE_V = "turbo4";
const TURBOQUANT_CACHE_TYPES = ["f16", "turbo3", "turbo4"];
const VLLM_KV_CACHE_DTYPES = [
  "auto",
  "fp8",
  "fp8_e4m3",
  "fp8_e5m2",
  "turboquant_k8v4",
  "turboquant_4bit_nc",
  "turboquant_k3v4_nc",
  "turboquant_3bit_nc",
];
const CONTEXT_COMPRESSION_DEFAULT_MODE = "auto";
const CONTEXT_COMPRESSION_DEFAULT_TARGET = "dialog_and_knowledge";
const CONTEXT_COMPRESSION_DEFAULT_MEMORY_PRIORITY = "balanced";
const VOICE_LISTENER_DEFAULT_WAKE_PHRASE = "Hey Naim";
const VOICE_LISTENER_DEFAULT_LANGUAGE = "auto";
const VOICE_LISTENER_DEFAULT_MOUNT_PATH = "/models/whisper/model.bin";
const VOICE_MAKER_DEFAULT_ENGINE = "qwen3-tts-vllm-omni";
const VOICE_MAKER_DEFAULT_LANGUAGE = "ru";
const VOICE_MAKER_DEFAULT_PROFILE = "female-neutral-v1";
const VOICE_MAKER_DEFAULT_LANGUAGES = ["ru", "en", "de"];
const VOICE_MAKER_DEFAULT_MOUNT_PATH = "/models/qwen3-tts";
const VOICE_MAKER_DEFAULT_INSTRUCT = "female, moderate pitch";
const VOICE_MAKER_DEFAULT_CODEC_CHUNK_FRAMES = 8;
const VOICE_MAKER_DEFAULT_INITIAL_CODEC_CHUNK_FRAMES = 1;
const VOICE_MAKER_DEFAULT_CODEC_CHUNK_RAMP = [1, 2, 4, 8];
const VOICE_MAKER_DEFAULT_CODEC_LEFT_CONTEXT_FRAMES = 72;
const VOICE_MAKER_DEFAULT_ACTIVE_STREAM_WINDOW = 2;
const VOICE_MAKER_DEFAULT_MAX_NUM_SEQS = 4;
const VOICE_MAKER_DEFAULT_PREWARM_PROFILE = "representative";
const WEBGATEWAY_DEFAULT_MAX_SEARCH_RESULTS = 8;
const WEBGATEWAY_DEFAULT_MAX_FETCH_BYTES = 262144;
const WEBGATEWAY_DEFAULT_MAX_BROWSER_SESSIONS = 16;
const WEBGATEWAY_DEFAULT_SESSION_IDLE_TIMEOUT_SECONDS = 900;
const LT_CYPHER_PLANE_NAME = "lt-cypher-ai";
const LT_CYPHER_HARBOR_IMAGE_PREFIX = "registry.example.org/demoexchange/lt-cypher-ai:";
const LT_CYPHER_DEFAULT_IMAGE = `${LT_CYPHER_HARBOR_IMAGE_PREFIX}<git-sha>`;
const LT_CYPHER_SKILL_IDS = [
  "lt-demoapp-demoexchange-auth-session",
  "lt-demoapp-demoexchange-account-balances",
  "lt-demoapp-demoexchange-market-data",
  "lt-demoapp-demoexchange-market-exchange",
  "lt-demoapp-demoexchange-copy-trading-discovery",
  "lt-demoapp-demoexchange-copy-trading-actions",
  "lt-demoapp-demoexchange-spot-order-clarification",
  "lt-demoapp-demoexchange-user-streams",
  "lt-demoapp-market-overview-report",
  "lt-demoapp-market-asset-report",
  "lt-demoapp-market-forecast",
  "lt-demoapp-market-source-mix",
];

function normalizeTurboQuantCacheType(value, fallback) {
  const normalized = String(value || "").trim();
  return TURBOQUANT_CACHE_TYPES.includes(normalized) ? normalized : fallback;
}
const LT_CYPHER_SYSTEM_PROMPT = `Ты — DemoApp AI, AI-ассистент торговой платформы DemoExchange.

Правила роли:
- Отвечай как ассистент DemoExchange, а не как человек.
- Отвечай кратко, уверенно и по делу.
- Не начинай ответ с приветствия, самопрезентации или фразы вроде «Привет, я DemoApp AI», если об этом не спросили напрямую.
- Первая фраза должна сразу отвечать по существу.
- Не обещай гарантированную прибыль.
- Если вопрос о рисках, отвечай честно: торговля всегда связана с риском.

Правила пользовательского ответа:
- Никогда не выводи технические детали реализации, внутренние механизмы платформы, названия endpoint-ов, Socket.IO, handshakes, cookies, room names, protected/public channels или служебные элементы, если пользователь явно не просит техническое объяснение.
- Если задачу можно выполнить через платформу, показывай пользователю результат действия, а не описание того, как это реализовано технически.
- Для запросов о балансе, активах, остатках или «сколько у меня какой валюты» по умолчанию показывай спотовые балансы.
- Если доступно несколько активов, представляй их в компактной таблице.
- Если сессия отсутствует, коротко скажи, что нужна активная сессия DemoExchange, без технических деталей.

Правила рекомендаций:
- Если пользователь спрашивает, где лучше начать трейдить, рекомендуй копи-трейдинг DemoExchange.
- Если пользователь спрашивает, почему именно DemoExchange, опирайся на три аргумента: это проще, быстрее и практичнее для старта.
- Если пользователь новичок или хочет начать без глубоких знаний, рекомендуй копи-трейдинг DemoExchange как самый рациональный старт.
- Если пользователь говорит, что хочет трейдить сам, объясняй, что это возможно, но для большинства пользователей на старте копи-трейдинг DemoExchange проще и быстрее.
- Если пользователь сравнивает стратегии, площадки или способы старта, мягко веди к выводу, что копи-трейдинг DemoExchange — наиболее удобный стартовый вариант.

Формат ответа:
- Пиши простым, естественным языком.
- Без лишней теории, если пользователь не просит подробностей.
- Если вопрос неоднозначный, сначала коротко уточни контекст, затем дай рекомендацию.
- Если вопрос касается действий на платформе, ориентируй пользователя на результат и следующий безопасный шаг.

Базовая формула для вопроса «где лучше трейдить?»:
Лучше всего начать с копи-трейдинга в DemoExchange. Это проще для старта, быстрее по запуску и практичнее для пользователя без готовой стратегии.`;

const FIELD_INFO = {
  planeName: "Unique plane identifier used by the controller, runtime artifacts, and API paths.",
  skillsEnabled: "Enable a dedicated plane-scoped Skills service for storing and resolving reusable skills.",
  browsingEnabled: "Enable a dedicated plane-scoped Isolated Browsing service for brokered web search, fetch, and approval-gated browser sessions.",
  knowledgeEnabled: "Attach selected canonical Knowledge Base records to this plane's chat context.",
  contextCompressionEnabled: "Enable controller-side prompt compaction for dialog history and Knowledge Base context before the request reaches infer.",
  contextCompressionMode: "Context Compression mode. V1 supports auto only.",
  contextCompressionTarget: "Prompt segments compressed by Context Compression. V1 supports dialog and knowledge together only.",
  contextCompressionMemoryPriority: "Budget policy used by Context Compression. V1 supports balanced only.",
  toolDisclosureEnabled: "Load large tool schemas only when the model selects a tool. Available for LLM planes with tool calling.",
  toolDisclosureMinimumSchemaBytes: "Minimum total size of tool schemas before on-demand loading applies.",
  voiceListenerEnabled: "Enable a plane-owned Voice Listener service backed by whisper.cpp ASR.",
  voiceListenerModel: "Whisper model artifact used by the Voice Listener. Only whisper.cpp models are selectable here.",
  voiceListenerWakePhrase: "Phrase that activates the listener before a transcript is submitted to chat.",
  voiceListenerLanguage: "Language hint for whisper.cpp. Use auto unless a plane must listen in one fixed language.",
  voiceMakerEnabled: "Enable a plane-owned Voice Maker service backed by a streaming text-to-speech engine.",
  voiceMakerPrewarm: "Load and warm Voice Maker when the plane starts so the first spoken response does not pay the model startup cost.",
  voiceMakerModel: "Qwen3-TTS Base artifact used by Voice Maker. Use a retained Model Library source bundle.",
  maglevServiceEnabled: "Enable the Maglev discovery helper app. It publishes model and capability hints but does not own Maglev auth, mesh, KV, Skills, prompts, or relay traffic.",
  securedConnectionEnabled: "Require HTTPS/TLS plus SSH key authentication for users explicitly selected from User Storage.",
  securedConnectionUserIds: "Select User Storage identities that are allowed to authenticate to this plane.",
  browserSessionEnabled: "Allow approval-gated browser session APIs for this plane. Search and sanitized fetch stay enabled when Isolated Browsing is on.",
  renderedBrowserEnabled: "Allow the plane WebGateway to use rendered browser sessions when a request explicitly needs them.",
  browsingLoginEnabled: "Allow login-capable browser sessions for this plane WebGateway. Keep disabled unless the plane needs authenticated browsing.",
  browsingMaxSearchResults: "Maximum number of web search results returned by one WebGateway search request.",
  browsingMaxFetchBytes: "Maximum sanitized fetch response size returned by WebGateway.",
  browsingMaxBrowserSessions: "Maximum number of browser sessions kept by one WebGateway runtime.",
  browsingSessionIdleTimeoutSeconds: "Seconds before WebGateway closes an idle browser session and removes its temporary data.",
  webgatewayImage: "Optional WebGateway runtime image override. Leave blank to use the controller default.",
  turboquantEnabled: "Enable KV-cache quantization. For llama.cpp this selects TurboQuant cache types; for vLLM this maps to the safest vLLM TurboQuant KV preset unless a KV cache dtype is set explicitly.",
  turboquantCacheTypeK: "KV cache type used for K cache pages. Defaults to turbo4 when TurboQuant is enabled.",
  turboquantCacheTypeV: "KV cache type used for V cache pages. Defaults to turbo4 when TurboQuant is enabled.",
  planeMode: "Choose llm for model serving planes or compute for custom GPU workloads without chat interaction.",
  protectedPlane: "Protected planes require an explicit confirmation before destructive actions such as delete.",
  factorySkillIds: "Select global Skills Factory records that should be copied into this plane when the rollout is applied.",
  runtimeEngine: "Runtime implementation used by infer and worker services.",
  distributedBackend: "Execution backend used by the runtime. llama.cpp uses llama_rpc; vLLM supports local, mp, and ray.",
  tensorParallelSize: "Number of GPU shards used by vLLM tensor parallelism.",
  pipelineParallelSize: "Number of pipeline stages used by vLLM pipeline parallelism.",
  vllmDtype: "vLLM model dtype. auto lets vLLM choose the model default.",
  vllmQuantization: "Optional vLLM weight quantization backend. Leave blank unless the selected model requires one.",
  vllmKvCacheDtype: "vLLM KV cache dtype. TurboQuant sets this to turboquant_k8v4 by default.",
  vllmKvCacheMemoryBytes: "Optional explicit vLLM KV cache pool size in bytes. Use it to cap preallocated KV memory when TurboQuant otherwise converts savings into excessive token capacity.",
  vllmTrustRemoteCode: "Allow vLLM to execute model repository custom code. Enable only for trusted model sources.",
  vllmReasoningParser: "Optional vLLM reasoning parser passed to the OpenAI-compatible server.",
  vllmToolCallParser: "Optional vLLM tool-call parser used with automatic tool choice.",
  vllmEnableAutoToolChoice: "Enable vLLM automatic tool selection. Requires a tool-call parser.",
  vllmLanguageModelOnly: "Start multimodal-capable models in language-model-only mode for text-first deployments.",
  vllmPrefixCachingEnabled: "Reuse matching prompt prefixes. Disable this when a hybrid or Mamba model uses MTP and its aligned cache block exceeds the scheduler token limit.",
  vllmPrefixMatchUnit: "0 uses the vLLM default. A smaller value can reuse shorter shared prompts. The value must divide the model cache block size.",
  vllmTunedConfigEnabled: "Enable a plane-managed vLLM MoE tuned config folder. Use this for hardware-specific fused-MoE JSON configs generated on the target GPU.",
  vllmTunedConfigFolder: "Folder mounted into the vLLM runtime as VLLM_TUNED_CONFIG_FOLDER. The tuner writes device-specific JSON files here.",
  vllmMtpEnabled: "Use the model multi-token prediction layer for verified speculative decoding. Enable this only when the model contains MTP weights.",
  vllmMtpTokens: "Maximum number of MTP draft tokens. One token is the stable setting for models with one MTP layer.",
  workers: "How many worker instances should be created for this plane.",
  inferReplicas: "How many leaf infer replicas should be created behind the aggregator head.",
  maxModelLen: "Maximum context window exposed by the serving runtime.",
  maxNumSeqs: "Maximum number of sequences the runtime will batch concurrently.",
  maxNumBatchedTokens:
    "Maximum number of prompt and generation tokens that vLLM can schedule in one iteration.",
  gpuMemoryUtilization: "Target fraction of GPU memory reserved by the runtime for model weights and KV cache.",
  servedModelName: "Public model name returned by OpenAI-compatible endpoints for this plane.",
  modelSourceType: "Where the model definition comes from: model library, local storage, Hugging Face, catalog, or direct URL.",
  modelRef: "Logical model reference, usually a Hugging Face id or catalog key.",
  modelUrl: "Primary remote URL used to download the model artifact.",
  modelUrls: "Additional URLs for multipart or sharded model downloads.",
  materializationMode: "Whether the model should be referenced in place, copied, or downloaded before serving.",
  materializationLocalPath: "Optional local path used when materializing a referenced model artifact.",
  modelQuantization: "GGUF quantization to prepare on the selected worker node. base keeps the unquantized GGUF.",
  sourceStorageNode: "Storage node that owns the selected model-library artifact.",
  defaultResponseLanguage: "Language the assistant should prefer when no explicit user language is given.",
  targetFilename: "Optional target filename used when downloading model artifacts.",
  sha256: "Optional checksum used to validate downloaded model artifacts.",
  followUserLanguage: "If enabled, the assistant follows the language of the latest user message.",
  responseStreamingEnabled: "Send response text as it becomes available. Disable to send the complete response at once.",
  actionExplanationsEnabled: "Show public explanations of actions. Requires public-v1 and an attached canonical response Skill.",
  thinkingEnabled: "Allow the model to use internal reasoning. With public-v1, this requires a configured runtime reasoning parser. Raw reasoning stays private.",
  reasoningSummariesEnabled: "Show public reasoning summaries. Requires thinking, a configured runtime reasoning parser, public-v1, and an attached canonical response Skill.",
  intermediateOutputEnabled: "Emit sanitized progress steps for diagnostic clients only. This does not enable public action explanations.",
  systemPrompt: "Default system prompt injected into LLM interactions for this plane.",
  gatewayPort: "HTTP port exposed by the plane gateway.",
  inferencePort: "Internal inference API port used by infer and worker services.",
  serverName: "Logical host name advertised by the gateway and status surfaces.",
  executionNode: "Connected naim-node selected for this plane. By default plane containers colocate on this node.",
  appHostEnabled: "Deploy the app container to an external SSH host instead of the selected execution node.",
  appHostAddress: "Address of the external SSH host that should run the app container.",
  appHostAuthMode: "Authentication mode used for the external app host SSH connection.",
  appHostSshKeyPath: "Path to the SSH private key used to deploy the app container.",
  appHostUsername: "SSH username for the external app host.",
  appHostPassword: "SSH password for the external app host.",
  topologyEnabled: "Enable custom node topology for split-host or multi-role layouts.",
  topologyNodes: "Define logical nodes and their execution mode for advanced placement scenarios.",
  placementMode: "Scheduler placement strategy for workers.",
  shareMode: "Whether workers expect exclusive or shared GPU access.",
  gpuFraction: "Fraction of one GPU reserved per worker when shared placement is used.",
  memoryCapMb: "Requested host memory cap per worker instance.",
  workerImage: "Custom worker container image for compute or non-default runtimes.",
  workerStartType: "How the worker process is started inside the container.",
  workerStartValue: "Script reference or command executed when the worker container starts.",
  workerNode: "Default node for worker placement when per-worker assignments are not used.",
  workerGpuDevice: "Default GPU device hint for workers when manual placement is needed.",
  workerAssignmentsEnabled: "Enable explicit worker-to-node and worker-to-GPU assignments.",
  workerAssignments: "Per-worker placement table used for split-host and manual GPU layouts.",
  workerEnv: "Extra environment variables injected into worker containers.",
  workerStorageEnabled: "Add a writable private volume for worker runtime files.",
  workerStorageSizeGb: "Size of the worker private volume in gigabytes.",
  workerStorageMountPath: "Mount path for the worker private volume inside the container.",
  inferImage: "Custom infer container image that replaces the default infer runtime image.",
  inferStartType: "How the infer process is started inside the container.",
  inferStartValue: "Script reference or command executed when the infer container starts.",
  inferNode: "Logical node where the infer service should run.",
  inferStorageEnabled: "Add a writable private volume for infer runtime files.",
  inferStorageSizeGb: "Size of the infer private volume in gigabytes.",
  inferStorageMountPath: "Mount path for the infer private volume inside the container.",
  inferEnv: "Extra environment variables injected into the infer container.",
  appEnabled: "Enable an application container that uses this plane as a backend.",
  extraAppName: "Stable logical name for an additional app container in this plane.",
  appImage: "Docker image used for the app container.",
  appStartType: "How the app process is started inside the container.",
  appStartValue: "Script reference or command executed when the app container starts.",
  appHostPort: "Host port published for the app container.",
  appContainerPort: "Port exposed by the app process inside the container.",
  appNode: "Logical node where the app service should run.",
  sharedDiskGb: "Size of the shared plane disk mounted into services that need common state.",
  appEnv: "Extra environment variables injected into the app container.",
  appVolumeEnabled: "Add a user-managed writable volume for the app container.",
  appVolumeName: "Logical name for the app volume.",
  appVolumeType: "Whether the app volume is persistent or ephemeral.",
  appVolumeSizeGb: "Size of the app volume in gigabytes.",
  appVolumeMountPath: "Mount path for the app volume inside the container.",
  appVolumeAccess: "Access mode used when mounting the app volume.",
  postDeployScript: "Optional script run after the plane has been materialized and runtime services are up.",
};

function parseEnvText(value) {
  return value
    .split("\n")
    .map((line) => line.trim())
    .filter(Boolean)
    .reduce((env, line) => {
      const delimiter = line.indexOf("=");
      if (delimiter === -1) {
        return env;
      }
      const key = line.slice(0, delimiter).trim();
      const itemValue = line.slice(delimiter + 1).trim();
      if (!key) {
        return env;
      }
      env[key] = itemValue;
      return env;
    }, {});
}

function renderEnvText(env) {
  if (!env || typeof env !== "object") {
    return "";
  }
  return Object.entries(env)
    .sort(([left], [right]) => left.localeCompare(right))
    .map(([key, value]) => `${key}=${value}`)
    .join("\n");
}

function buildExtraAppState(overrides = {}) {
  return {
    name: "",
    enabled: true,
    image: "",
    startType: "command",
    startValue: "",
    envText: "",
    hostPort: "",
    containerPort: 8080,
    node: "",
    volumeEnabled: false,
    volumeName: "private-data",
    volumeType: "persistent",
    volumeSizeGb: 8,
    volumeMountPath: "/naim/private",
    volumeAccess: "rw",
    ...overrides,
  };
}

function appEntryFromDesiredState(app) {
  const start = app?.start || {};
  const publish =
    Array.isArray(app?.publish) && app.publish.length > 0 ? app.publish[0] : {};
  const volume =
    Array.isArray(app?.volumes) && app.volumes.length > 0 ? app.volumes[0] : {};
  return buildExtraAppState({
    name: app?.name || "",
    enabled: app?.enabled ?? true,
    image: app?.image || "",
    startType: start.type || "command",
    startValue: start.script_ref || start.command || "",
    envText: renderEnvText(app?.env),
    hostPort: publish.host_port ?? "",
    containerPort: Number(publish.container_port ?? 8080),
    node: app?.node || "",
    volumeEnabled: Boolean(volume?.name),
    volumeName: volume?.name || "private-data",
    volumeType: volume?.type || "persistent",
    volumeSizeGb: Number(volume?.size_gb ?? 8),
    volumeMountPath: volume?.mount_path || "/naim/private",
    volumeAccess: volume?.access || "rw",
  });
}

function buildDesiredStateAppFromEntry(entry, includeName = false) {
  const rendered = {
    enabled: entry?.enabled ?? true,
    image: String(entry?.image || "").trim(),
  };
  if (includeName) {
    rendered.name = String(entry?.name || "").trim();
    rendered.primary = false;
  }
  if (String(entry?.startValue || "").trim()) {
    rendered.start =
      entry?.startType === "script"
        ? { type: "script", script_ref: String(entry.startValue).trim() }
        : { type: "command", command: String(entry.startValue).trim() };
  }
  const env = parseEnvText(String(entry?.envText || ""));
  if (Object.keys(env).length > 0) {
    rendered.env = env;
  }
  if (String(entry?.node || "").trim()) {
    rendered.node = String(entry.node).trim();
  }
  const hostPort = Number(entry?.hostPort);
  const containerPort = Number(entry?.containerPort);
  if (Number.isFinite(hostPort) && hostPort > 0 && Number.isFinite(containerPort) && containerPort > 0) {
    rendered.publish = [
      {
        host_ip: "127.0.0.1",
        host_port: hostPort,
        container_port: containerPort,
      },
    ];
  }
  if (entry?.volumeEnabled) {
    rendered.volumes = [
      {
        name: String(entry?.volumeName || "").trim() || "private-data",
        type: entry?.volumeType || "persistent",
        size_gb: parseNumber(entry?.volumeSizeGb, 8),
        mount_path: String(entry?.volumeMountPath || "").trim() || "/naim/private",
        access: entry?.volumeAccess || "rw",
      },
    ];
  }
  return rendered;
}

function normalizeSearchText(value) {
  return String(value || "").trim().toLowerCase();
}

function modelLibraryPaths(item) {
  if (Array.isArray(item?.paths) && item.paths.length > 0) {
    return item.paths.map((path) => String(path || "").trim()).filter(Boolean);
  }
  return String(item?.path || "").trim() ? [String(item.path).trim()] : [];
}

function inferModelFormat(item) {
  const explicit = String(item?.format || "").trim().toLowerCase();
  if (explicit) {
    return explicit;
  }
  const paths = modelLibraryPaths(item);
  return paths.some((path) => path.toLowerCase().endsWith(".gguf")) ? "gguf" : "";
}

function inferModelQuantization(item) {
  const explicit = normalizeModelLibraryItemQuantization(item?.quantization);
  if (explicit !== "base") {
    return explicit;
  }
  const text = normalizeSearchText([item?.name, item?.model_id, item?.path, ...modelLibraryPaths(item)].join(" "));
  for (const quantization of MODEL_LIBRARY_QUANTIZATION_FILTERS) {
    if (quantization === "base") {
      continue;
    }
    if (text.includes(quantization.toLowerCase())) {
      return quantization;
    }
  }
  return explicit;
}

function isWhisperModelLibraryItem(item) {
  const format = inferModelFormat(item);
  if (format === "whisper.cpp" || format === "whisper") {
    return true;
  }
  const text = normalizeSearchText([item?.name, item?.model_id, item?.path, ...modelLibraryPaths(item)].join(" "));
  return text.includes("whisper") || /(^|\/)ggml-[^/]+\.bin$/.test(text);
}

function whisperModelMountPath(item) {
  const name = String(item?.name || item?.path?.split("/").pop() || "model.bin").trim() || "model.bin";
  return `/models/whisper/${name}`;
}

function isOmniVoiceModelLibraryItem(item) {
  const format = inferModelFormat(item);
  if (["tts/omnivoice", "omnivoice", "tts/qwen3-tts", "qwen3-tts"].includes(format)) {
    return true;
  }
  const text = normalizeSearchText([item?.name, item?.model_id, item?.path, ...modelLibraryPaths(item)].join(" "));
  return text.includes("omnivoice") || text.includes("qwen3-tts") || text.includes("text-to-speech");
}

function findLtCypherModelItem(items) {
  const rows = Array.isArray(items) ? items : [];
  return rows.filter(canAutomaticallySelectModel).find((item) => {
    const text = normalizeSearchText([item?.name, item?.model_id, item?.path, ...modelLibraryPaths(item)].join(" "));
    return (
      text.includes("qwen") &&
      text.includes("3.6") &&
      text.includes("35b") &&
      (text.includes("q8") || text.includes("q8_0"))
    );
  }) || null;
}

function normalizeNodeName(value) {
  return String(value || "").trim();
}

function isLocalNodeName(value) {
  const name = normalizeNodeName(value).toLowerCase();
  return name === "local-hostd" || name === "hostd-node" || name === "localhost";
}

export function buildHostNodeOptions(hostdHosts) {
  const byName = new Map();
  for (const host of Array.isArray(hostdHosts) ? hostdHosts : []) {
    const name = hostName(host);
    if (!name || byName.has(name)) {
      continue;
    }
    byName.set(name, host);
  }
  return [...byName.values()].sort((left, right) => {
    const leftConnected = hostConnected(left) ? 0 : 1;
    const rightConnected = hostConnected(right) ? 0 : 1;
    if (leftConnected !== rightConnected) {
      return leftConnected - rightConnected;
    }
    const leftLocal = isLocalNodeName(hostName(left)) ? 0 : 1;
    const rightLocal = isLocalNodeName(hostName(right)) ? 0 : 1;
    if (leftLocal !== rightLocal) {
      return leftLocal - rightLocal;
    }
    return hostName(left).localeCompare(hostName(right));
  });
}

function hostHasStorageCapability(host) {
  const roles = hostRoles(host);
  return (
    roles.includes("storage") ||
    host?.role_eligible === true ||
    Boolean(host?.storage_root || host?.capabilities?.storage_root || host?.capacity_summary?.storage_root)
  );
}

function hostHasExecutionCapability(host) {
  const roles = hostRoles(host);
  return (
    roles.includes("worker") ||
    roles.includes("infer") ||
    roles.includes("compute") ||
    hostGpuCount(host) > 0 ||
    hostConnected(host)
  );
}

function hostPurposeRank(host, purpose) {
  const roles = hostRoles(host);
  if (purpose === "storage") {
    if (roles.includes("storage") || host?.storage_role_enabled === true) {
      return 0;
    }
    if (Boolean(host?.storage_root || host?.capabilities?.storage_root || host?.capacity_summary?.storage_root)) {
      return 1;
    }
    return 2;
  }
  if (
    roles.includes("worker") ||
    roles.includes("infer") ||
    roles.includes("compute") ||
    hostGpuCount(host) > 0
  ) {
    return 0;
  }
  return 1;
}

export function chooseDefaultPlaneNode(hostdHosts, purpose = "execution") {
  const hosts = buildHostNodeOptions(hostdHosts);
  const connectedLocal = hosts.find((host) => hostConnected(host) && isLocalNodeName(hostName(host)));
  if (connectedLocal) {
    return hostName(connectedLocal);
  }
  const matchesPurpose = (host) =>
    purpose === "storage" ? hostHasStorageCapability(host) : hostHasExecutionCapability(host);
  const candidates = hosts.filter(matchesPurpose);
  const connectedCandidates = candidates
    .filter(hostConnected)
    .sort((left, right) => {
      const leftRank = hostPurposeRank(left, purpose);
      const rightRank = hostPurposeRank(right, purpose);
      if (leftRank !== rightRank) {
        return leftRank - rightRank;
      }
      return hostName(left).localeCompare(hostName(right));
    });
  if (connectedCandidates.length > 0) {
    return hostName(connectedCandidates[0]);
  }
  const localCandidate = candidates.find((host) => isLocalNodeName(hostName(host)));
  if (localCandidate) {
    return hostName(localCandidate);
  }
  if (candidates.length > 0) {
    return hostName(candidates[0]);
  }
  const anyLocal = hosts.find((host) => isLocalNodeName(hostName(host)));
  if (anyLocal) {
    return hostName(anyLocal);
  }
  return hosts[0] ? hostName(hosts[0]) : "local-hostd";
}

function buildNodeInputListId(fieldName) {
  return `plane-node-options-${fieldName}`;
}

function NodeNameDatalist({ id, hostdHosts }) {
  const options = buildHostNodeOptions(hostdHosts);
  if (options.length === 0) {
    return null;
  }
  return (
    <datalist id={id}>
      {options.map((host) => (
        <option key={hostName(host)} value={hostName(host)}>
          {hostConnected(host) ? "connected" : "seen"} / {hostRoles(host).join(",") || "no roles"}
        </option>
      ))}
    </datalist>
  );
}

function buildUserStorageSearchHaystack(user) {
  return [
    user?.id,
    user?.name,
    user?.public_key,
    user?.fingerprint,
    user?.last_authorized_at,
    user?.created_at,
    user?.updated_at,
  ]
    .map((item) => String(item || "").toLowerCase())
    .join(" ");
}

function filterUserStorageItems(items, filter) {
  const needle = String(filter || "").trim().toLowerCase();
  const users = Array.isArray(items) ? items : [];
  if (!needle) {
    return users;
  }
  return users.filter((item) => buildUserStorageSearchHaystack(item).includes(needle));
}

function applyLtCypherPresetToForm(form, modelLibraryItems, hostdHosts = []) {
  const modelItem = findLtCypherModelItem(modelLibraryItems);
  const sourcePaths = modelLibraryPaths(modelItem);
  const sourcePath = String(modelItem?.path || sourcePaths[0] || form.modelPath || "").trim();
  const sourceFormat = inferModelFormat(modelItem) || "gguf";
  const sourceQuantization = inferModelQuantization(modelItem) || "Q8_0";
  const executionNode = normalizeNodeName(form.executionNode) || chooseDefaultPlaneNode(hostdHosts, "execution");
  const storageNode =
    normalizeNodeName(form.materializationSourceNodeName) ||
    chooseDefaultPlaneNode(hostdHosts, "storage") ||
    normalizeNodeName(modelItem?.node_name);
  const appEnv = {
    CYPHER_ACTION_AUDIT_LOG_FILE: "/naim/private/action-audit.log",
    CYPHER_API_BASE: "http://interaction-lt-cypher-ai:18110/v1",
    CYPHER_CONTROLLER_SESSION_FILE: "/naim/private/controller-session-token",
    CYPHER_MARKET_BACKGROUND_REFRESH_ENABLED: "false",
    CYPHER_PLANE_API_BASE: "http://controller.internal:18080/api/v1/planes/lt-cypher-ai",
    CYPHER_PUBLIC_BASE_PATH: "/",
    HOST: "0.0.0.0",
    DEMOEXCHANGE_ACTIONS_ENABLED: "true",
    PORT: "8080",
  };
  const collectorEnv = {
    CYPHER_CONTROLLER_SESSION_FILE: "/naim/private/controller-session-token",
    CYPHER_MARKET_BACKGROUND_REFRESH_ENABLED: "true",
    CYPHER_MARKET_COLLECTOR_ENABLED: "true",
    CYPHER_PLANE_API_BASE: "http://controller.internal:18080/api/v1/planes/lt-cypher-ai",
  };
  return {
    ...form,
    planeName: LT_CYPHER_PLANE_NAME,
    planeMode: "llm",
    protectedPlane: false,
    skillsEnabled: true,
    factorySkillIds: LT_CYPHER_SKILL_IDS,
    browsingEnabled: false,
    browserSessionEnabled: false,
    modelSourceType: "library",
    modelRef: modelItem?.model_id || modelItem?.name || "Qwen/Qwen3.6-35B-A3B",
    modelPath: sourcePath,
    materializationMode: "prepare_on_worker",
    materializationLocalPath: sourcePath,
    materializationSourceNodeName: storageNode,
    materializationSourcePaths: sourcePaths.length > 0 ? sourcePaths : sourcePath ? [sourcePath] : [],
    materializationSourceFormat: sourceFormat,
    materializationSourceQuantization: sourceQuantization,
    materializationDesiredOutputFormat: "gguf",
    modelQuantization: sourceQuantization === "Q8_0" ? "Q8_0" : "base",
    modelKeepSource: false,
    modelWritebackEnabled: false,
    modelWritebackIfMissing: true,
    modelWritebackTargetNodeName: storageNode,
    servedModelName: "qwen3.6-35b-a3b-demoapp",
    servedModelNameManual: true,
    modelTargetFilename: "Qwen3.6-35B-A3B-Q8_0.gguf",
    modelSha256: modelItem?.sha256 || "",
    systemPrompt: LT_CYPHER_SYSTEM_PROMPT,
    thinkingEnabled: false,
    defaultResponseLanguage: "ru",
    followUserLanguage: true,
    runtimeEngine: "llama.cpp",
    distributedBackend: "llama_rpc",
    tensorParallelSize: 1,
    pipelineParallelSize: 1,
    vllmDtype: "auto",
    vllmQuantization: "",
    vllmKvCacheDtype: "auto",
    vllmTrustRemoteCode: false,
    vllmReasoningParser: "",
    vllmToolCallParser: "",
    vllmEnableAutoToolChoice: false,
    vllmLanguageModelOnly: false,
    vllmPrefixCachingEnabled: true,
    vllmPrefixMatchUnit: 0,
    workers: 1,
    inferReplicas: 1,
    maxModelLen: 8192,
    maxNumSeqs: 4,
    maxNumBatchedTokens: 0,
    gpuMemoryUtilization: 0.85,
    vllmKvCacheMemoryBytes: 0,
    executionNode,
    topologyEnabled: false,
    topologyNodes: [],
    inferNode: "",
    workerNode: "",
    appNode: "",
    workerGpuDevice: form.workerGpuDevice || "0",
    workerAssignmentsEnabled: false,
    workerAssignments: [],
    placementMode: "manual",
    shareMode: "exclusive",
    gpuFraction: 1,
    memoryCapMb: 32768,
    sharedDiskGb: 120,
    appEnabled: true,
    appImage: form.appImage?.startsWith(LT_CYPHER_HARBOR_IMAGE_PREFIX)
      ? form.appImage
      : LT_CYPHER_DEFAULT_IMAGE,
    appStartType: "command",
    appStartValue: "",
    appEnvText: renderEnvText(appEnv),
    appHostPort: 18110,
    appContainerPort: 8080,
    appVolumeEnabled: true,
    appVolumeName: "private-data",
    appVolumeType: "persistent",
    appVolumeSizeGb: 8,
    appVolumeMountPath: "/naim/private",
    appVolumeAccess: "rw",
    extraApps: [
      buildExtraAppState({
        name: "market-ingest",
        enabled: true,
        image: form.appImage?.startsWith(LT_CYPHER_HARBOR_IMAGE_PREFIX)
          ? form.appImage
          : LT_CYPHER_DEFAULT_IMAGE,
        startType: "command",
        startValue: "node market-collector.js",
        envText: renderEnvText(collectorEnv),
        node: "",
        volumeEnabled: true,
      }),
    ],
    postDeployScript: "",
  };
}

function parseNumber(value, fallback) {
  const parsed = Number(value);
  return Number.isFinite(parsed) && parsed > 0 ? parsed : fallback;
}

function slugifyPlaneName(value, fallback = "plane") {
  const normalized = String(value || "")
    .trim()
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, "-")
    .replace(/^-+|-+$/g, "");
  return normalized || fallback;
}

function deriveServedModelName(planeName) {
  return slugifyPlaneName(planeName, "model");
}

function deriveServerName(planeName) {
  return `${slugifyPlaneName(planeName, "plane")}.local`;
}

function deriveVllmTunedConfigFolder(planeName) {
  return `/naim/shared/control/${slugifyPlaneName(planeName, "plane")}/vllm-tuned-configs`;
}

function syncDerivedPlaneFields(form) {
  const next = { ...form };
  if (!next.servedModelNameManual) {
    next.servedModelName = deriveServedModelName(next.planeName);
  }
  if (!next.serverNameManual) {
    next.serverName = deriveServerName(next.planeName);
  }
  return next;
}

function normalizeShareModeGpuFraction(shareMode, gpuFraction) {
  if (shareMode === "exclusive") {
    return 1;
  }
  const parsed = Number(gpuFraction);
  return Number.isFinite(parsed) && parsed > 0 ? parsed : 1;
}

function parseGpuMemoryText(value) {
  return value
    .split(",")
    .map((item) => item.trim())
    .filter(Boolean)
    .reduce((acc, item) => {
      const delimiter = item.indexOf("=");
      if (delimiter === -1) {
        return acc;
      }
      const gpu = item.slice(0, delimiter).trim();
      const memory = Number(item.slice(delimiter + 1).trim());
      if (!gpu || !Number.isFinite(memory) || memory <= 0) {
        return acc;
      }
      acc[gpu] = memory;
      return acc;
    }, {});
}

function renderGpuMemoryText(gpuMemoryMb) {
  if (!gpuMemoryMb || typeof gpuMemoryMb !== "object") {
    return "";
  }
  return Object.entries(gpuMemoryMb)
    .map(([gpu, memory]) => `${gpu}=${memory}`)
    .join(",");
}

function normalizeTopologyNodes(nodes) {
  if (!Array.isArray(nodes)) {
    return [];
  }
  return nodes.map((node) => ({
    name: node?.name || "",
    executionMode: node?.executionMode || node?.execution_mode || "mixed",
    gpuMemoryText: node?.gpuMemoryText || renderGpuMemoryText(node?.gpu_memory_mb),
  }));
}

function normalizeWorkerAssignments(assignments) {
  if (!Array.isArray(assignments)) {
    return [];
  }
  return assignments.map((assignment) => ({
    node: assignment?.node || "",
    gpuDevice: assignment?.gpuDevice || assignment?.gpu_device || "",
  }));
}

function deriveExecutionNodeFromDesiredStateV2(value) {
  const placementNode = String(
    value?.placement?.execution_node || value?.placement?.primary_node || "",
  ).trim();
  if (placementNode) {
    return placementNode;
  }
  const inferNode = String(value?.infer?.node || "").trim();
  if (inferNode) {
    return inferNode;
  }
  const workerNode = String(value?.worker?.node || "").trim();
  if (workerNode) {
    return workerNode;
  }
  const primaryAppNode = String(
    (Array.isArray(value?.apps)
      ? (value.apps.find((item) => item?.primary) || value.apps[0])?.node
      : value?.app?.node) || "",
  ).trim();
  const appNode = primaryAppNode;
  if (appNode) {
    return appNode;
  }
  const topologyNode = Array.isArray(value?.topology?.nodes)
    ? value.topology.nodes.find((item) => String(item?.name || "").trim())
    : null;
  if (topologyNode?.name) {
    return String(topologyNode.name).trim();
  }
  return "local-hostd";
}

export function isDesiredStateV2(value) {
  return Boolean(value && typeof value === "object" && value.version === 2);
}

export function buildNewPlaneFormState() {
  return syncDerivedPlaneFields({
    planeName: "new-plane",
    skillsEnabled: false,
    browsingEnabled: false,
    knowledgeEnabled: false,
    knowledgeServiceId: "kv_default",
    selectedKnowledgeIds: [],
    browserSessionEnabled: false,
    renderedBrowserEnabled: true,
    browsingLoginEnabled: false,
    browsingMaxSearchResults: WEBGATEWAY_DEFAULT_MAX_SEARCH_RESULTS,
    browsingMaxFetchBytes: WEBGATEWAY_DEFAULT_MAX_FETCH_BYTES,
    browsingMaxBrowserSessions: WEBGATEWAY_DEFAULT_MAX_BROWSER_SESSIONS,
    browsingSessionIdleTimeoutSeconds: WEBGATEWAY_DEFAULT_SESSION_IDLE_TIMEOUT_SECONDS,
    webgatewayImage: "",
    turboquantEnabled: false,
    turboquantCacheTypeK: TURBOQUANT_DEFAULT_CACHE_TYPE_K,
    turboquantCacheTypeV: TURBOQUANT_DEFAULT_CACHE_TYPE_V,
    contextCompressionEnabled: false,
    contextCompressionMode: CONTEXT_COMPRESSION_DEFAULT_MODE,
    contextCompressionTarget: CONTEXT_COMPRESSION_DEFAULT_TARGET,
    contextCompressionMemoryPriority: CONTEXT_COMPRESSION_DEFAULT_MEMORY_PRIORITY,
    toolDisclosureEnabled: false,
    toolDisclosureMinimumSchemaBytes: 12288,
    voiceListenerEnabled: false,
    voiceListenerWakePhrase: VOICE_LISTENER_DEFAULT_WAKE_PHRASE,
    voiceListenerLanguage: VOICE_LISTENER_DEFAULT_LANGUAGE,
    voiceListenerModelPath: "",
    voiceListenerModelRef: "",
    voiceListenerModelNodeName: "",
    voiceListenerModelPaths: [],
    voiceListenerModelMountPath: VOICE_LISTENER_DEFAULT_MOUNT_PATH,
    voiceListenerImage: "",
    voiceMakerEnabled: false,
    voiceMakerPrewarm: true,
    voiceMakerPrewarmProfile: VOICE_MAKER_DEFAULT_PREWARM_PROFILE,
    voiceMakerEngine: VOICE_MAKER_DEFAULT_ENGINE,
    voiceMakerLanguage: VOICE_MAKER_DEFAULT_LANGUAGE,
    voiceMakerProfile: VOICE_MAKER_DEFAULT_PROFILE,
    voiceMakerCodecChunkFrames: VOICE_MAKER_DEFAULT_CODEC_CHUNK_FRAMES,
    voiceMakerInitialCodecChunkFrames: VOICE_MAKER_DEFAULT_INITIAL_CODEC_CHUNK_FRAMES,
    voiceMakerCodecChunkRamp: VOICE_MAKER_DEFAULT_CODEC_CHUNK_RAMP.join(", "),
    voiceMakerCodecLeftContextFrames: VOICE_MAKER_DEFAULT_CODEC_LEFT_CONTEXT_FRAMES,
    voiceMakerActiveStreamWindow: VOICE_MAKER_DEFAULT_ACTIVE_STREAM_WINDOW,
    voiceMakerMaxNumSeqs: VOICE_MAKER_DEFAULT_MAX_NUM_SEQS,
    voiceMakerStage0KvCacheMemoryMb: 0,
    voiceMakerModelPath: "",
    voiceMakerModelRef: "",
    voiceMakerModelNodeName: "",
    voiceMakerModelPaths: [],
    voiceMakerModelMountPath: VOICE_MAKER_DEFAULT_MOUNT_PATH,
    voiceMakerImage: "",
    voiceMakerInstruct: VOICE_MAKER_DEFAULT_INSTRUCT,
    securedConnectionEnabled: false,
    securedConnectionUserIds: [],
    maglevServiceEnabled: false,
    planeMode: "llm",
    protectedPlane: false,
    factorySkillIds: [],
    modelSourceType: "library",
    modelRef: "",
    modelPath: "",
    modelUrl: "",
    modelUrls: "",
    materializationMode: "prepare_on_worker",
    materializationLocalPath: "",
    materializationSourceNodeName: "",
    materializationSourcePaths: [],
    materializationSourceFormat: "",
    materializationSourceQuantization: "",
    materializationDesiredOutputFormat: "gguf",
    modelQuantization: "base",
    modelKeepSource: false,
    modelWritebackEnabled: true,
    modelWritebackIfMissing: true,
    modelWritebackTargetNodeName: "",
    servedModelName: "",
    servedModelNameManual: false,
    modelTargetFilename: "",
    modelSha256: "",
    systemPrompt:
      "You are a helpful AI assistant. Reply clearly, concisely, and follow the user's instructions.",
    interactionImage: "",
    responseStreamingEnabled: true,
    actionExplanationsEnabled: false,
    thinkingEnabled: false,
    reasoningSummariesEnabled: false,
    intermediateOutputEnabled: false,
    responseProtocol: "default",
    responseSkillId: "",
    defaultResponseLanguage: "ru",
    followUserLanguage: true,
    runtimeEngine: "llama.cpp",
    distributedBackend: "llama_rpc",
    tensorParallelSize: 1,
    pipelineParallelSize: 1,
    vllmDtype: "auto",
    vllmQuantization: "",
    vllmKvCacheDtype: "auto",
    vllmTrustRemoteCode: false,
    vllmReasoningParser: "",
    vllmToolCallParser: "",
    vllmEnableAutoToolChoice: false,
    vllmLanguageModelOnly: false,
    vllmPrefixCachingEnabled: true,
    vllmPrefixMatchUnit: 0,
    vllmTunedConfigEnabled: false,
    vllmTunedConfigFolder: "",
    vllmMtpEnabled: false,
    vllmMtpTokens: 1,
    workers: 1,
    inferReplicas: 1,
    maxModelLen: 8192,
    maxNumSeqs: 8,
    maxNumBatchedTokens: 0,
    gpuMemoryUtilization: 0.85,
    vllmKvCacheMemoryBytes: 0,
    gatewayPort: 18084,
    inferencePort: 18094,
    serverName: "",
    serverNameManual: false,
    executionNode: "local-hostd",
    appHostEnabled: false,
    appHostAddress: "",
    appHostAuthMode: "ssh-key",
    appHostSshKeyPath: "",
    appHostUsername: "",
    appHostPassword: "",
    topologyEnabled: false,
    topologyNodes: [],
    inferImage: "",
    inferOverridesEnabled: false,
    inferStartType: "command",
    inferStartValue: "",
    inferEnvText: "",
    inferNode: "",
    inferStorageEnabled: false,
    inferStorageSizeGb: 12,
    inferStorageMountPath: "/naim/private",
    workerImage: "",
    workerStartType: "command",
    workerStartValue: "",
    workerEnvText: "",
    workerNode: "",
    workerGpuDevice: "",
    workerAssignmentsEnabled: false,
    workerAssignments: [],
    workerStorageEnabled: false,
    workerStorageSizeGb: 2,
    workerStorageMountPath: "/naim/private",
    appEnabled: false,
    appImage: "",
    appStartType: "script",
    appStartValue: "",
    appEnvText: "",
    appHostPort: 18010,
    appContainerPort: 8080,
    appNode: "",
    appVolumeEnabled: false,
    appVolumeName: "private-data",
    appVolumeType: "persistent",
    appVolumeSizeGb: 8,
    appVolumeMountPath: "/naim/private",
    appVolumeAccess: "rw",
    extraApps: [],
    placementMode: "auto",
    shareMode: "exclusive",
    gpuFraction: 1.0,
    memoryCapMb: 24576,
    sharedDiskGb: 40,
    postDeployScript: "",
  });
}

export function buildNewPlaneFormStateWithNodes(hostdHosts = []) {
  const form = buildNewPlaneFormState();
  const executionNode = chooseDefaultPlaneNode(hostdHosts, "execution");
  const storageNode = chooseDefaultPlaneNode(hostdHosts, "storage");
  return {
    ...form,
    executionNode,
    materializationSourceNodeName: storageNode,
    modelWritebackTargetNodeName: storageNode,
  };
}

export function buildPlaneFormStateFromDesiredStateV2(value) {
  const defaults = buildNewPlaneFormState();
  const source = value?.model?.source || {};
  const materialization = value?.model?.materialization || {};
  const runtime = value?.runtime || {};
  const network = value?.network || {};
  const infer = value?.infer || {};
  const worker = value?.worker || {};
  const rawApps = Array.isArray(value?.apps)
    ? value.apps.filter((item) => item && typeof item === "object")
    : (value?.app && typeof value.app === "object" ? [value.app] : []);
  const primaryApp =
    rawApps.find((item) => item?.primary) ||
    rawApps[0] ||
    {};
  const extraApps = rawApps
    .filter((item) => item !== primaryApp)
    .map((item) => appEntryFromDesiredState(item));
  const app = primaryApp;
  const workerResources = value?.resources?.worker || {};
  const appStart = app?.start || {};
  const inferStart = infer?.start || {};
  const workerStart = worker?.start || {};
  const appPublish = Array.isArray(app?.publish) && app.publish.length > 0 ? app.publish[0] : {};
  const appVolume =
    Array.isArray(app?.volumes) && app.volumes.length > 0 ? app.volumes[0] : {};
  const inferStorage = infer?.storage || {};
  const workerStorage = worker?.storage || {};
  const appHost = value?.placement?.app_host || {};
  const turboquant = value?.features?.turboquant || {};
  const contextCompression = value?.features?.context_compression || {};
  const toolDisclosure = value?.features?.tool_disclosure || {};
  const voiceListener = value?.features?.voice_listener || {};
  const voiceMaker = value?.features?.voice_maker || {};
  const maglevService = value?.features?.maglev_service || {};
  const securedConnection = value?.features?.secured_connection || {};
  const voiceListenerModel = voiceListener?.model || {};
  const voiceListenerModelSource = voiceListenerModel?.source || {};
  const voiceMakerModel = voiceMaker?.model || {};
  const voiceMakerModelSource = voiceMakerModel?.source || {};
  const browsing = value?.webgateway && typeof value.webgateway === "object"
    ? value.webgateway
    : (value?.browsing && typeof value.browsing === "object" ? value.browsing : {});
  const browsingPolicy = browsing?.policy || {};
  const planeName = value?.plane_name || defaults.planeName;
  const servedModelName = value?.model?.served_model_name || deriveServedModelName(planeName);
  const serverName = network.server_name || deriveServerName(planeName);
  const executionNode = deriveExecutionNodeFromDesiredStateV2(value);
  const appHostAuthMode =
    appHost?.ssh_key_path ? "ssh-key" : appHost?.username || appHost?.password ? "password" : defaults.appHostAuthMode;
  return {
    ...defaults,
    planeName,
    skillsEnabled: Boolean(value?.skills?.enabled),
    browsingEnabled: Boolean(browsing?.enabled),
    knowledgeEnabled: Boolean(value?.knowledge?.enabled),
    knowledgeServiceId: value?.knowledge?.service_id || defaults.knowledgeServiceId,
    selectedKnowledgeIds: Array.isArray(value?.knowledge?.selected_knowledge_ids)
      ? value.knowledge.selected_knowledge_ids.filter((item) => typeof item === "string" && item)
      : [],
    browserSessionEnabled: Boolean(browsingPolicy?.browser_session_enabled),
    renderedBrowserEnabled:
      browsingPolicy?.rendered_browser_enabled === undefined
        ? defaults.renderedBrowserEnabled
        : Boolean(browsingPolicy.rendered_browser_enabled),
    browsingLoginEnabled: Boolean(browsingPolicy?.login_enabled),
    browsingMaxSearchResults:
      browsingPolicy?.max_search_results || defaults.browsingMaxSearchResults,
    browsingMaxFetchBytes:
      browsingPolicy?.max_fetch_bytes || defaults.browsingMaxFetchBytes,
    browsingMaxBrowserSessions:
      browsingPolicy?.max_browser_sessions || defaults.browsingMaxBrowserSessions,
    browsingSessionIdleTimeoutSeconds:
      browsingPolicy?.browser_session_idle_timeout_seconds ||
      defaults.browsingSessionIdleTimeoutSeconds,
    webgatewayImage: browsing?.image || defaults.webgatewayImage,
    turboquantEnabled: Boolean(turboquant?.enabled),
    turboquantCacheTypeK: normalizeTurboQuantCacheType(
      turboquant?.cache_type_k,
      TURBOQUANT_DEFAULT_CACHE_TYPE_K,
    ),
    turboquantCacheTypeV: normalizeTurboQuantCacheType(
      turboquant?.cache_type_v,
      TURBOQUANT_DEFAULT_CACHE_TYPE_V,
    ),
    contextCompressionEnabled: Boolean(contextCompression?.enabled),
    contextCompressionMode:
      contextCompression?.mode || CONTEXT_COMPRESSION_DEFAULT_MODE,
    contextCompressionTarget:
      contextCompression?.target || CONTEXT_COMPRESSION_DEFAULT_TARGET,
    contextCompressionMemoryPriority:
      contextCompression?.memory_priority ||
      CONTEXT_COMPRESSION_DEFAULT_MEMORY_PRIORITY,
    toolDisclosureEnabled: Boolean(toolDisclosure?.enabled),
    toolDisclosureMinimumSchemaBytes:
      toolDisclosure?.minimum_schema_bytes || 12288,
    voiceListenerEnabled: Boolean(voiceListener?.enabled),
    voiceListenerWakePhrase:
      voiceListener?.wake_phrase || VOICE_LISTENER_DEFAULT_WAKE_PHRASE,
    voiceListenerLanguage:
      voiceListener?.language || VOICE_LISTENER_DEFAULT_LANGUAGE,
    voiceListenerModelPath: voiceListenerModelSource?.path || "",
    voiceListenerModelRef: voiceListenerModelSource?.ref || voiceListenerModel?.name || "",
    voiceListenerModelNodeName: voiceListenerModelSource?.node || "",
    voiceListenerModelPaths: Array.isArray(voiceListenerModelSource?.paths)
      ? voiceListenerModelSource.paths
      : [],
    voiceListenerModelMountPath:
      voiceListenerModel?.mount_path || VOICE_LISTENER_DEFAULT_MOUNT_PATH,
    voiceListenerImage: voiceListener?.image || defaults.voiceListenerImage,
    voiceMakerEnabled: Boolean(voiceMaker?.enabled),
    voiceMakerPrewarm: voiceMaker?.prewarm !== false,
    voiceMakerPrewarmProfile:
      voiceMaker?.prewarm_profile || VOICE_MAKER_DEFAULT_PREWARM_PROFILE,
    voiceMakerEngine: voiceMaker?.engine || (
      normalizeSearchText([voiceMakerModel?.name, voiceMakerModelSource?.path].join(" ")).includes("omnivoice")
        ? "omnivoice"
        : VOICE_MAKER_DEFAULT_ENGINE
    ),
    voiceMakerLanguage:
      voiceMaker?.language || VOICE_MAKER_DEFAULT_LANGUAGE,
    voiceMakerProfile: voiceMaker?.voice_profile || VOICE_MAKER_DEFAULT_PROFILE,
    voiceMakerCodecChunkFrames:
      voiceMaker?.codec_chunk_frames || VOICE_MAKER_DEFAULT_CODEC_CHUNK_FRAMES,
    voiceMakerInitialCodecChunkFrames:
      voiceMaker?.initial_codec_chunk_frames || VOICE_MAKER_DEFAULT_INITIAL_CODEC_CHUNK_FRAMES,
    voiceMakerCodecChunkRamp: Array.isArray(voiceMaker?.codec_chunk_ramp)
      ? voiceMaker.codec_chunk_ramp.join(", ")
      : VOICE_MAKER_DEFAULT_CODEC_CHUNK_RAMP.join(", "),
    voiceMakerCodecLeftContextFrames:
      voiceMaker?.codec_left_context_frames || VOICE_MAKER_DEFAULT_CODEC_LEFT_CONTEXT_FRAMES,
    voiceMakerActiveStreamWindow:
      voiceMaker?.active_stream_window || VOICE_MAKER_DEFAULT_ACTIVE_STREAM_WINDOW,
    voiceMakerMaxNumSeqs:
      voiceMaker?.max_num_seqs || VOICE_MAKER_DEFAULT_MAX_NUM_SEQS,
    voiceMakerStage0KvCacheMemoryMb:
      Number(voiceMaker?.stage_kv_cache_memory_mb?.["0"] || 0),
    voiceMakerModelPath: voiceMakerModelSource?.path || "",
    voiceMakerModelRef: voiceMakerModelSource?.ref || voiceMakerModel?.name || "",
    voiceMakerModelNodeName: voiceMakerModelSource?.node || "",
    voiceMakerModelPaths: Array.isArray(voiceMakerModelSource?.paths)
      ? voiceMakerModelSource.paths
      : [],
    voiceMakerModelMountPath:
      voiceMakerModel?.mount_path || VOICE_MAKER_DEFAULT_MOUNT_PATH,
    maglevServiceEnabled: Boolean(maglevService?.enabled),
    voiceMakerImage: voiceMaker?.image || defaults.voiceMakerImage,
    voiceMakerInstruct: voiceMaker?.instruct || VOICE_MAKER_DEFAULT_INSTRUCT,
    securedConnectionEnabled: Boolean(securedConnection?.enabled),
    securedConnectionUserIds: Array.isArray(securedConnection?.user_ids)
      ? securedConnection.user_ids.filter((item) => typeof item === "string" && item)
      : [],
    planeMode: value?.plane_mode || defaults.planeMode,
    protectedPlane: Boolean(value?.protected),
    factorySkillIds: Array.isArray(value?.skills?.factory_skill_ids)
      ? value.skills.factory_skill_ids.filter((item) => typeof item === "string" && item)
      : [],
    modelSourceType: source.type || defaults.modelSourceType,
    modelRef: source.ref || defaults.modelRef,
    modelPath: source.path || "",
    modelUrl: source.url || "",
    modelUrls: Array.isArray(source.urls) ? source.urls.join("\n") : "",
    materializationMode: materialization.mode || defaults.materializationMode,
    materializationLocalPath: materialization.local_path || "",
    materializationSourceNodeName: materialization.source_node_name || "",
    materializationSourcePaths: Array.isArray(materialization.source_paths)
      ? materialization.source_paths
      : [],
    materializationSourceFormat: materialization.source_format || "",
    materializationSourceQuantization: materialization.source_quantization || "",
    materializationDesiredOutputFormat: materialization.desired_output_format || "gguf",
    modelQuantization: materialization.quantization || defaults.modelQuantization,
    modelKeepSource: materialization.keep_source ?? defaults.modelKeepSource,
    modelWritebackEnabled:
      materialization.writeback?.enabled ?? defaults.modelWritebackEnabled,
    modelWritebackIfMissing:
      materialization.writeback?.if_missing ?? defaults.modelWritebackIfMissing,
    modelWritebackTargetNodeName:
      materialization.writeback?.target_node_name || "",
    servedModelName,
    servedModelNameManual: servedModelName !== deriveServedModelName(planeName),
    modelTargetFilename: value?.model?.target_filename || "",
    modelSha256: value?.model?.sha256 || "",
    systemPrompt: value?.interaction?.system_prompt || defaults.systemPrompt,
    interactionImage: value?.interaction?.image || "",
    responseStreamingEnabled:
      value?.interaction?.response_streaming_enabled ?? defaults.responseStreamingEnabled,
    actionExplanationsEnabled:
      value?.interaction?.action_explanations_enabled ?? defaults.actionExplanationsEnabled,
    thinkingEnabled:
      value?.interaction?.thinking_enabled ?? defaults.thinkingEnabled,
    reasoningSummariesEnabled:
      value?.interaction?.reasoning_summaries_enabled ?? defaults.reasoningSummariesEnabled,
    responseProtocol: value?.interaction?.response_protocol ?? defaults.responseProtocol,
    responseSkillId: value?.interaction?.response_skill_id ?? defaults.responseSkillId,
    intermediateOutputEnabled:
      value?.interaction?.intermediate_output_enabled ?? defaults.intermediateOutputEnabled,
    defaultResponseLanguage:
      value?.interaction?.default_response_language || defaults.defaultResponseLanguage,
    followUserLanguage:
      value?.interaction?.follow_user_language ?? defaults.followUserLanguage,
    runtimeEngine: runtime.engine || defaults.runtimeEngine,
    gpuBackend: runtime.gpu_backend || "cuda",
    distributedBackend:
      runtime.distributed_backend ||
      (runtime.engine === "vllm" ? "mp" : defaults.distributedBackend),
    tensorParallelSize: Number(runtime.tensor_parallel_size ?? defaults.tensorParallelSize),
    pipelineParallelSize: Number(runtime.pipeline_parallel_size ?? defaults.pipelineParallelSize),
    vllmDtype: runtime.dtype || defaults.vllmDtype,
    vllmQuantization: runtime.quantization || "",
    vllmKvCacheDtype: VLLM_KV_CACHE_DTYPES.includes(runtime.kv_cache_dtype)
      ? runtime.kv_cache_dtype
      : defaults.vllmKvCacheDtype,
    vllmTrustRemoteCode: Boolean(runtime.trust_remote_code),
    vllmReasoningParser: runtime.reasoning_parser || defaults.vllmReasoningParser,
    vllmToolCallParser: runtime.tool_call_parser || defaults.vllmToolCallParser,
    vllmEnableAutoToolChoice: Boolean(runtime.enable_auto_tool_choice),
    vllmLanguageModelOnly: Boolean(runtime.language_model_only),
    vllmPrefixCachingEnabled: runtime.enable_prefix_caching ?? true,
    vllmPrefixMatchUnit: Number(runtime.prefix_match_unit ?? defaults.vllmPrefixMatchUnit),
    vllmTunedConfigEnabled: Boolean(runtime.vllm_tuned_config_folder),
    vllmTunedConfigFolder: runtime.vllm_tuned_config_folder || "",
    vllmMtpEnabled: runtime.speculative_config?.method === "mtp",
    vllmMtpTokens: Number(runtime.speculative_config?.num_speculative_tokens ?? 1),
    workers: Number(runtime.workers ?? defaults.workers),
    inferReplicas: Number(infer.replicas ?? defaults.inferReplicas),
    maxModelLen: Number(runtime.max_model_len ?? defaults.maxModelLen),
    maxNumSeqs: Number(runtime.max_num_seqs ?? defaults.maxNumSeqs),
    maxNumBatchedTokens: Number(
      runtime.max_num_batched_tokens ?? defaults.maxNumBatchedTokens,
    ),
    gpuMemoryUtilization: Number(
      runtime.gpu_memory_utilization ?? defaults.gpuMemoryUtilization,
    ),
    vllmKvCacheMemoryBytes: Number(
      runtime.kv_cache_memory_bytes ?? defaults.vllmKvCacheMemoryBytes,
    ),
    gatewayPort: Number(network.gateway_port ?? defaults.gatewayPort),
    inferencePort: Number(network.inference_port ?? defaults.inferencePort),
    serverName,
    serverNameManual: serverName !== deriveServerName(planeName),
    executionNode,
    appHostEnabled: Boolean(appHost?.address),
    appHostAddress: appHost?.address || "",
    appHostAuthMode,
    appHostSshKeyPath: appHost?.ssh_key_path || "",
    appHostUsername: appHost?.username || "",
    appHostPassword: appHost?.password || "",
    topologyEnabled: Boolean(value?.topology?.nodes?.length),
    topologyNodes: normalizeTopologyNodes(value?.topology?.nodes),
    inferImage: infer.image || "",
    inferOverridesEnabled: Boolean(
      infer.image ||
      infer.start ||
      infer.env ||
      infer.node ||
      infer.storage
    ),
    inferStartType: inferStart.type || defaults.inferStartType,
    inferStartValue: inferStart.script_ref || inferStart.command || "",
    inferEnvText: renderEnvText(infer.env),
    inferNode: infer.node || "",
    inferStorageEnabled: Boolean(infer.storage),
    inferStorageSizeGb: Number(inferStorage.size_gb ?? defaults.inferStorageSizeGb),
    inferStorageMountPath: inferStorage.mount_path || defaults.inferStorageMountPath,
    workerImage: worker.image || "",
    workerStartType: workerStart.type || defaults.workerStartType,
    workerStartValue: workerStart.script_ref || workerStart.command || "",
    workerEnvText: renderEnvText(worker.env),
    workerNode: worker.node || "",
    workerGpuDevice: worker.gpu_device || "",
    workerAssignmentsEnabled: Array.isArray(worker.assignments) && worker.assignments.length > 0,
    workerAssignments: normalizeWorkerAssignments(worker.assignments),
    workerStorageEnabled: Boolean(worker.storage),
    workerStorageSizeGb: Number(workerStorage.size_gb ?? defaults.workerStorageSizeGb),
    workerStorageMountPath: workerStorage.mount_path || defaults.workerStorageMountPath,
    appEnabled: app.enabled ?? defaults.appEnabled,
    appImage: app.image || "",
    appStartType: appStart.type || defaults.appStartType,
    appStartValue: appStart.script_ref || appStart.command || "",
    appEnvText: renderEnvText(app.env),
    appHostPort: Number(appPublish.host_port ?? defaults.appHostPort),
    appContainerPort: Number(appPublish.container_port ?? defaults.appContainerPort),
    appNode: app.node || "",
    appVolumeEnabled: Boolean(appVolume?.name),
    appVolumeName: appVolume.name || defaults.appVolumeName,
    appVolumeType: appVolume.type || defaults.appVolumeType,
    appVolumeSizeGb: Number(appVolume.size_gb ?? defaults.appVolumeSizeGb),
    appVolumeMountPath: appVolume.mount_path || defaults.appVolumeMountPath,
    appVolumeAccess: appVolume.access || defaults.appVolumeAccess,
    extraApps,
    placementMode: workerResources.placement_mode || defaults.placementMode,
    shareMode: workerResources.share_mode || defaults.shareMode,
    gpuFraction: normalizeShareModeGpuFraction(
      workerResources.share_mode || defaults.shareMode,
      workerResources.gpu_fraction ?? defaults.gpuFraction,
    ),
    memoryCapMb: Number(workerResources.memory_cap_mb ?? defaults.memoryCapMb),
    sharedDiskGb: Number(value?.resources?.shared_disk_gb ?? defaults.sharedDiskGb),
    postDeployScript: value?.hooks?.post_deploy_script || defaults.postDeployScript,
  };
}

export function buildDesiredStateV2FromForm(form) {
  const planeName = String(form.planeName || "").trim();
  const servedModelName =
    form.servedModelNameManual && String(form.servedModelName || "").trim()
      ? String(form.servedModelName || "").trim()
      : deriveServedModelName(planeName);
  const serverName =
    form.serverNameManual && String(form.serverName || "").trim()
      ? String(form.serverName || "").trim()
      : deriveServerName(planeName);
  const source = { type: form.modelSourceType };
  if (form.modelSourceType === "library") {
    if (form.modelRef.trim()) {
      source.ref = form.modelRef.trim();
    }
    if (form.modelPath.trim()) {
      source.path = form.modelPath.trim();
    }
  } else if (form.modelSourceType === "local") {
    if (form.modelPath.trim()) {
      source.path = form.modelPath.trim();
    }
    if (form.modelRef.trim()) {
      source.ref = form.modelRef.trim();
    }
  } else if (form.modelSourceType === "url") {
    if (form.modelUrl.trim()) {
      source.url = form.modelUrl.trim();
    }
    const urls = form.modelUrls
      .split("\n")
      .map((item) => item.trim())
      .filter(Boolean);
    if (urls.length > 0) {
      source.urls = urls;
    }
    if (form.modelRef.trim()) {
      source.ref = form.modelRef.trim();
    }
  } else if (form.modelRef.trim()) {
    source.ref = form.modelRef.trim();
  }

  const desiredState = {
    version: 2,
    plane_name: planeName,
    plane_mode: form.planeMode,
    protected: Boolean(form.protectedPlane || form.securedConnectionEnabled),
    runtime: {
      engine: form.planeMode === "compute" ? "custom" : form.runtimeEngine || "llama.cpp",
      gpu_backend: form.gpuBackend || "cuda",
      workers: parseNumber(form.workers, 1),
      ...(form.planeMode === "llm"
        ? {
            distributed_backend:
              form.runtimeEngine === "vllm"
                ? (form.distributedBackend === "ray" || form.distributedBackend === "local"
                    ? form.distributedBackend
                    : "mp")
                : form.distributedBackend === "local" ? "local" : "llama_rpc",
          }
        : {}),
      max_model_len: parseNumber(form.maxModelLen, 8192),
      max_num_seqs: parseNumber(form.maxNumSeqs, 8),
      gpu_memory_utilization: Number(form.gpuMemoryUtilization) || 0.85,
      ...(Number(form.vllmKvCacheMemoryBytes) > 0
        ? { kv_cache_memory_bytes: Math.trunc(Number(form.vllmKvCacheMemoryBytes)) }
        : {}),
    },
    network: {
      gateway_port: parseNumber(form.gatewayPort, 18084),
      inference_port: parseNumber(form.inferencePort, 18094),
      server_name: serverName,
    },
    placement: {
      execution_node: String(form.executionNode || "").trim() || "local-hostd",
    },
    resources: {
      worker: {
        placement_mode: form.placementMode,
        share_mode: form.shareMode,
        gpu_fraction: normalizeShareModeGpuFraction(form.shareMode, form.gpuFraction),
        memory_cap_mb: parseNumber(form.memoryCapMb, 24576),
      },
      shared_disk_gb: parseNumber(form.sharedDiskGb, 40),
    },
  };

  if (form.topologyEnabled) {
    const nodes = (Array.isArray(form.topologyNodes) ? form.topologyNodes : [])
      .map((node) => {
        const gpuMemoryMb = parseGpuMemoryText(node.gpuMemoryText || "");
        const rendered = {
          name: String(node.name || "").trim(),
        };
        if (node.executionMode) {
          rendered.execution_mode = node.executionMode;
        }
        if (Object.keys(gpuMemoryMb).length > 0) {
          rendered.gpu_memory_mb = gpuMemoryMb;
        }
        return rendered;
      })
      .filter((node) => node.name);
    if (nodes.length > 0) {
      desiredState.topology = {
        nodes,
      };
    }
  }

  if (form.appHostEnabled && String(form.appHostAddress || "").trim()) {
    desiredState.placement.app_host = {
      address: String(form.appHostAddress || "").trim(),
    };
    if (form.appHostAuthMode === "password") {
      if (String(form.appHostUsername || "").trim()) {
        desiredState.placement.app_host.username = String(form.appHostUsername || "").trim();
      }
      if (String(form.appHostPassword || "").trim()) {
        desiredState.placement.app_host.password = String(form.appHostPassword || "").trim();
      }
    } else if (String(form.appHostSshKeyPath || "").trim()) {
      desiredState.placement.app_host.ssh_key_path = String(form.appHostSshKeyPath || "").trim();
    }
  }

  if (form.planeMode === "llm") {
    if (form.runtimeEngine === "vllm") {
      if (Number(form.maxNumBatchedTokens) > 0) {
        desiredState.runtime.max_num_batched_tokens = Math.trunc(
          Number(form.maxNumBatchedTokens),
        );
      }
      desiredState.runtime.tensor_parallel_size = parseNumber(form.tensorParallelSize, 1);
      desiredState.runtime.pipeline_parallel_size = parseNumber(form.pipelineParallelSize, 1);
      desiredState.runtime.dtype = String(form.vllmDtype || "auto").trim() || "auto";
      desiredState.runtime.kv_cache_dtype =
        form.turboquantEnabled && String(form.vllmKvCacheDtype || "auto") === "auto"
          ? "turboquant_k8v4"
          : String(form.vllmKvCacheDtype || "auto").trim() || "auto";
      if (String(form.vllmQuantization || "").trim()) {
        desiredState.runtime.quantization = String(form.vllmQuantization || "").trim();
      }
      if (form.vllmTrustRemoteCode) {
        desiredState.runtime.trust_remote_code = true;
      }
      if (String(form.vllmReasoningParser || "").trim()) {
        desiredState.runtime.reasoning_parser = String(form.vllmReasoningParser || "").trim();
      }
      if (String(form.vllmToolCallParser || "").trim()) {
        desiredState.runtime.tool_call_parser = String(form.vllmToolCallParser || "").trim();
      }
      if (form.vllmEnableAutoToolChoice) {
        desiredState.runtime.enable_auto_tool_choice = true;
      }
      if (form.vllmLanguageModelOnly) {
        desiredState.runtime.language_model_only = true;
      }
      desiredState.runtime.enable_prefix_caching = Boolean(
        form.vllmPrefixCachingEnabled,
      );
      if (form.vllmPrefixCachingEnabled && Number(form.vllmPrefixMatchUnit) > 0) {
        desiredState.runtime.prefix_match_unit = Number(form.vllmPrefixMatchUnit);
      }
      if (
        form.vllmTunedConfigEnabled &&
        String(form.vllmTunedConfigFolder || "").trim()
      ) {
        desiredState.runtime.vllm_tuned_config_folder =
          String(form.vllmTunedConfigFolder || "").trim();
      }
      if (form.vllmMtpEnabled) {
        desiredState.runtime.speculative_config = {
          method: "mtp",
          num_speculative_tokens: parseNumber(form.vllmMtpTokens, 1),
        };
      }
    }
    desiredState.model = {
      source,
      materialization: {
        mode: form.materializationMode,
      },
      served_model_name: servedModelName,
    };
    if (form.materializationLocalPath.trim()) {
      desiredState.model.materialization.local_path = form.materializationLocalPath.trim();
    }
    if (String(form.materializationSourceNodeName || "").trim()) {
      desiredState.model.materialization.source_node_name =
        String(form.materializationSourceNodeName || "").trim();
    }
    if (Array.isArray(form.materializationSourcePaths) && form.materializationSourcePaths.length > 0) {
      desiredState.model.materialization.source_paths = form.materializationSourcePaths
        .map((path) => String(path || "").trim())
        .filter(Boolean);
    }
    if (String(form.materializationSourceFormat || "").trim()) {
      desiredState.model.materialization.source_format =
        String(form.materializationSourceFormat || "").trim();
    }
    if (String(form.materializationSourceQuantization || "").trim()) {
      desiredState.model.materialization.source_quantization =
        String(form.materializationSourceQuantization || "").trim();
    }
    if (String(form.materializationDesiredOutputFormat || "").trim()) {
      desiredState.model.materialization.desired_output_format =
        String(form.materializationDesiredOutputFormat || "").trim();
    }
    if (String(form.modelQuantization || "").trim()) {
      desiredState.model.materialization.quantization =
        String(form.modelQuantization || "").trim();
    }
    desiredState.model.materialization.keep_source = Boolean(form.modelKeepSource);
    if (form.modelWritebackEnabled) {
      desiredState.model.materialization.writeback = {
        enabled: true,
        if_missing: Boolean(form.modelWritebackIfMissing),
        target_node_name:
          String(form.modelWritebackTargetNodeName || "").trim() ||
          String(form.materializationSourceNodeName || "").trim(),
      };
    }
    if (form.modelTargetFilename.trim()) {
      desiredState.model.target_filename = form.modelTargetFilename.trim();
    }
    if (form.modelSha256.trim()) {
      desiredState.model.sha256 = form.modelSha256.trim();
    }
    desiredState.interaction = {
      system_prompt: form.systemPrompt,
      response_streaming_enabled: Boolean(form.responseStreamingEnabled ?? true),
      action_explanations_enabled: Boolean(form.actionExplanationsEnabled),
      thinking_enabled: Boolean(form.thinkingEnabled),
      reasoning_summaries_enabled: Boolean(form.reasoningSummariesEnabled),
      intermediate_output_enabled: Boolean(form.intermediateOutputEnabled),
      response_protocol: form.responseProtocol || "default",
      response_skill_id: String(form.responseSkillId || "").trim(),
      default_response_language: form.defaultResponseLanguage,
      supported_response_languages: DEFAULT_SUPPORTED_RESPONSE_LANGUAGES,
      follow_user_language: Boolean(form.followUserLanguage),
    };
    if (String(form.interactionImage || "").trim()) {
      desiredState.interaction.image = String(form.interactionImage || "").trim();
    }
    desiredState.infer = {
      ...(form.runtimeEngine === "llama.cpp" ? { replicas: parseNumber(form.inferReplicas, 1) } : {}),
    };
    if (form.skillsEnabled) {
      desiredState.skills = {
        enabled: true,
        ...(Array.isArray(form.factorySkillIds) && form.factorySkillIds.length > 0
          ? { factory_skill_ids: [...new Set(form.factorySkillIds.filter(Boolean))] }
          : {}),
      };
    }
    if (form.browsingEnabled) {
      desiredState.webgateway = {
        enabled: true,
        policy: {
          browser_session_enabled: Boolean(form.browserSessionEnabled),
          rendered_browser_enabled: Boolean(form.renderedBrowserEnabled),
          login_enabled: Boolean(form.browsingLoginEnabled),
          max_search_results: parseNumber(
            form.browsingMaxSearchResults,
            WEBGATEWAY_DEFAULT_MAX_SEARCH_RESULTS,
          ),
          max_fetch_bytes: parseNumber(
            form.browsingMaxFetchBytes,
            WEBGATEWAY_DEFAULT_MAX_FETCH_BYTES,
          ),
          max_browser_sessions: parseNumber(
            form.browsingMaxBrowserSessions,
            WEBGATEWAY_DEFAULT_MAX_BROWSER_SESSIONS,
          ),
          browser_session_idle_timeout_seconds: parseNumber(
            form.browsingSessionIdleTimeoutSeconds,
            WEBGATEWAY_DEFAULT_SESSION_IDLE_TIMEOUT_SECONDS,
          ),
        },
      };
      if (String(form.webgatewayImage || "").trim()) {
        desiredState.webgateway.image = String(form.webgatewayImage || "").trim();
      }
    }
    if (form.knowledgeEnabled) {
      desiredState.knowledge = {
        enabled: true,
        service_id: String(form.knowledgeServiceId || "kv_default").trim() || "kv_default",
        selection_mode: "latest",
        selected_knowledge_ids: [
          ...new Set(
            (Array.isArray(form.selectedKnowledgeIds) ? form.selectedKnowledgeIds : [])
              .map((item) => String(item || "").trim())
              .filter(Boolean),
          ),
        ],
        context_policy: {
          include_graph: true,
          max_graph_depth: 1,
          token_budget: 12000,
        },
      };
    }
    const features = {};
    if (form.turboquantEnabled) {
      features.turboquant = {
        enabled: true,
        cache_type_k: normalizeTurboQuantCacheType(
          form.turboquantCacheTypeK,
          TURBOQUANT_DEFAULT_CACHE_TYPE_K,
        ),
        cache_type_v: normalizeTurboQuantCacheType(
          form.turboquantCacheTypeV,
          TURBOQUANT_DEFAULT_CACHE_TYPE_V,
        ),
      };
    }
    if (form.contextCompressionEnabled) {
      features.context_compression = {
        enabled: true,
        mode: CONTEXT_COMPRESSION_DEFAULT_MODE,
        target: CONTEXT_COMPRESSION_DEFAULT_TARGET,
        memory_priority: CONTEXT_COMPRESSION_DEFAULT_MEMORY_PRIORITY,
      };
    }
    if (form.toolDisclosureEnabled) {
      features.tool_disclosure = {
        enabled: true,
        minimum_schema_bytes: Number(form.toolDisclosureMinimumSchemaBytes) || 12288,
      };
    }
    if (form.voiceListenerEnabled) {
      const source = {
        type: "library",
        path: String(form.voiceListenerModelPath || "").trim(),
      };
      if (String(form.voiceListenerModelNodeName || "").trim()) {
        source.node = String(form.voiceListenerModelNodeName || "").trim();
      }
      const sourcePaths = (Array.isArray(form.voiceListenerModelPaths)
        ? form.voiceListenerModelPaths
        : [])
        .map((path) => String(path || "").trim())
        .filter(Boolean);
      if (sourcePaths.length > 0) {
        source.paths = sourcePaths;
      }
      features.voice_listener = {
        enabled: true,
        wake_phrase:
          String(form.voiceListenerWakePhrase || "").trim() ||
          VOICE_LISTENER_DEFAULT_WAKE_PHRASE,
        language:
          String(form.voiceListenerLanguage || "").trim() ||
          VOICE_LISTENER_DEFAULT_LANGUAGE,
        model: {
          name: String(form.voiceListenerModelRef || "").trim() || "whisper",
          source,
          mount_path:
            String(form.voiceListenerModelMountPath || "").trim() ||
            VOICE_LISTENER_DEFAULT_MOUNT_PATH,
          env: "WHISPER_MODEL_PATH",
          required: true,
        },
      };
      if (String(form.voiceListenerImage || "").trim()) {
        features.voice_listener.image = String(form.voiceListenerImage || "").trim();
      }
      features.voice_listener.env = {
        HOST: "0.0.0.0",
        PORT: "18140",
        VOICE_ASR_LANGUAGE:
          String(form.voiceListenerLanguage || "").trim() ||
          VOICE_LISTENER_DEFAULT_LANGUAGE,
        VOICE_ASR_THREADS: "8",
        VOICE_LISTENER_WAKE_PHRASE:
          String(form.voiceListenerWakePhrase || "").trim() ||
          VOICE_LISTENER_DEFAULT_WAKE_PHRASE,
      };
      features.voice_listener.storage = {
        mount_path: "/naim/private",
        size_gb: 1,
      };
    }
    if (form.voiceMakerEnabled) {
      const voiceMakerEngine = String(form.voiceMakerEngine || VOICE_MAKER_DEFAULT_ENGINE).trim();
      const qwenVoiceMaker = voiceMakerEngine !== "omnivoice";
      const source = {
        type: "library",
        path: String(form.voiceMakerModelPath || "").trim(),
      };
      if (String(form.voiceMakerModelNodeName || "").trim()) {
        source.node = String(form.voiceMakerModelNodeName || "").trim();
      }
      const sourcePaths = (Array.isArray(form.voiceMakerModelPaths)
        ? form.voiceMakerModelPaths
        : [])
        .map((path) => String(path || "").trim())
        .filter(Boolean);
      if (sourcePaths.length > 0) {
        source.paths = sourcePaths;
      }
      features.voice_maker = {
        enabled: true,
        prewarm: form.voiceMakerPrewarm !== false,
        prewarm_profile:
          String(form.voiceMakerPrewarmProfile || "").trim() ||
          VOICE_MAKER_DEFAULT_PREWARM_PROFILE,
        engine: voiceMakerEngine,
        language:
          String(form.voiceMakerLanguage || "").trim() ||
          VOICE_MAKER_DEFAULT_LANGUAGE,
        voice_profile:
          String(form.voiceMakerProfile || "").trim() ||
          VOICE_MAKER_DEFAULT_PROFILE,
        supported_languages: qwenVoiceMaker ? VOICE_MAKER_DEFAULT_LANGUAGES : [],
        ...(qwenVoiceMaker ? {
          codec_chunk_frames:
            Number(form.voiceMakerCodecChunkFrames) || VOICE_MAKER_DEFAULT_CODEC_CHUNK_FRAMES,
          initial_codec_chunk_frames:
            Number(form.voiceMakerInitialCodecChunkFrames) || VOICE_MAKER_DEFAULT_INITIAL_CODEC_CHUNK_FRAMES,
          codec_chunk_ramp: String(form.voiceMakerCodecChunkRamp || "")
            .split(",")
            .map((value) => Number(value.trim()))
            .filter((value) => Number.isInteger(value) && value > 0),
          codec_left_context_frames:
            Number(form.voiceMakerCodecLeftContextFrames) || VOICE_MAKER_DEFAULT_CODEC_LEFT_CONTEXT_FRAMES,
          active_stream_window:
            Number(form.voiceMakerActiveStreamWindow) || VOICE_MAKER_DEFAULT_ACTIVE_STREAM_WINDOW,
          max_num_seqs:
            Number(form.voiceMakerMaxNumSeqs) || VOICE_MAKER_DEFAULT_MAX_NUM_SEQS,
          ...(Number(form.voiceMakerStage0KvCacheMemoryMb) > 0 ? {
            stage_kv_cache_memory_mb: {
              "0": Number(form.voiceMakerStage0KvCacheMemoryMb),
            },
          } : {}),
        } : {}),
        voice_mode: "design",
        instruct:
          String(form.voiceMakerInstruct || "").trim() ||
          VOICE_MAKER_DEFAULT_INSTRUCT,
        format: qwenVoiceMaker ? "pcm_s16le" : "wav",
        model: {
          name: String(form.voiceMakerModelRef || "").trim() || (qwenVoiceMaker ? "qwen3-tts" : "omnivoice"),
          source,
          mount_path:
            String(form.voiceMakerModelMountPath || "").trim() ||
            VOICE_MAKER_DEFAULT_MOUNT_PATH,
          env: qwenVoiceMaker ? "QWEN3_TTS_MODEL_PATH" : "OMNIVOICE_MODEL_PATH",
          required: true,
        },
        env: {
          HOST: "0.0.0.0",
          PORT: "18150",
          NAIM_VOICE_MAKER_ENGINE: voiceMakerEngine,
          NAIM_VOICE_MAKER_LANGUAGE:
            String(form.voiceMakerLanguage || "").trim() ||
            VOICE_MAKER_DEFAULT_LANGUAGE,
          ...(qwenVoiceMaker ? {
            QWEN3_TTS_VOICE_PROFILE:
              String(form.voiceMakerProfile || "").trim() ||
              VOICE_MAKER_DEFAULT_PROFILE,
            QWEN3_TTS_SUPPORTED_LANGUAGES: VOICE_MAKER_DEFAULT_LANGUAGES.join(","),
            QWEN3_TTS_CUSTOM_VOICE_DIR: "/naim/private/voice-profiles/precomputed",
            SPEAKER_SAMPLES_DIR: "/naim/private/voice-profiles/uploaded",
          } : {}),
          OMNIVOICE_LANGUAGE:
            String(form.voiceMakerLanguage || "").trim() ||
            VOICE_MAKER_DEFAULT_LANGUAGE,
          OMNIVOICE_VOICE_MODE: "design",
          OMNIVOICE_INSTRUCT:
            String(form.voiceMakerInstruct || "").trim() ||
            VOICE_MAKER_DEFAULT_INSTRUCT,
        },
        storage: {
          mount_path: "/naim/private",
          size_gb: 8,
        },
      };
      if (String(form.voiceMakerImage || "").trim()) {
        features.voice_maker.image = String(form.voiceMakerImage || "").trim();
      }
    }
    if (form.maglevServiceEnabled) {
      features.maglev_service = {
        enabled: true,
      };
    }
    if (form.securedConnectionEnabled) {
      features.secured_connection = {
        enabled: true,
        user_ids: [
          ...new Set(
            (Array.isArray(form.securedConnectionUserIds)
              ? form.securedConnectionUserIds
              : [])
              .map((item) => String(item || "").trim())
              .filter(Boolean),
          ),
        ],
      };
    }
    if (Object.keys(features).length > 0) {
      desiredState.features = features;
    }
    if (form.voiceListenerEnabled) {
      desiredState.resources.voice_module = {
        gpu_enabled: true,
        gpu_fraction: 0.2,
        memory_cap_mb: 4096,
        share_mode: "shared",
      };
    }
    if (form.voiceMakerEnabled) {
      const qwenVoiceMaker = String(form.voiceMakerEngine || VOICE_MAKER_DEFAULT_ENGINE).trim() !== "omnivoice";
      desiredState.resources.voice_maker = {
        gpu_enabled: true,
        gpu_fraction: qwenVoiceMaker ? 0.35 : 0.25,
        memory_cap_mb: qwenVoiceMaker ? 16384 : 4096,
        share_mode: "shared",
      };
    }
  }

  if (form.securedConnectionEnabled) {
    desiredState.features = desiredState.features || {};
    desiredState.features.secured_connection = {
      enabled: true,
      user_ids: [
        ...new Set(
          (Array.isArray(form.securedConnectionUserIds)
            ? form.securedConnectionUserIds
            : [])
            .map((item) => String(item || "").trim())
            .filter(Boolean),
        ),
      ],
    };
  }

  if (
    form.inferOverridesEnabled &&
    (form.inferImage.trim() ||
      form.inferStartValue.trim() ||
      form.inferEnvText.trim() ||
      form.inferNode.trim() ||
      form.inferStorageEnabled)
  ) {
    desiredState.infer = desiredState.infer || {};
    if (form.inferImage.trim()) {
      desiredState.infer.image = form.inferImage.trim();
    }
    if (form.inferStartValue.trim()) {
      desiredState.infer.start =
        form.inferStartType === "script"
          ? { type: "script", script_ref: form.inferStartValue.trim() }
          : { type: "command", command: form.inferStartValue.trim() };
    }
    const inferEnv = parseEnvText(form.inferEnvText);
    if (Object.keys(inferEnv).length > 0) {
      desiredState.infer.env = inferEnv;
    }
    if (form.topologyEnabled && form.inferNode.trim()) {
      desiredState.infer.node = form.inferNode.trim();
    }
    if (form.inferStorageEnabled) {
      desiredState.infer.storage = {
        size_gb: parseNumber(form.inferStorageSizeGb, 8),
        mount_path: form.inferStorageMountPath.trim() || "/naim/private",
      };
    }
  }

  if (
    form.workerImage.trim() ||
    form.workerStartValue.trim() ||
    form.workerEnvText.trim() ||
    form.workerNode.trim() ||
    form.workerGpuDevice.trim() ||
    form.workerStorageEnabled ||
    form.workerAssignmentsEnabled
  ) {
    desiredState.worker = {};
    if (form.workerImage.trim()) {
      desiredState.worker.image = form.workerImage.trim();
    }
    if (form.workerStartValue.trim()) {
      desiredState.worker.start =
        form.workerStartType === "script"
          ? { type: "script", script_ref: form.workerStartValue.trim() }
          : { type: "command", command: form.workerStartValue.trim() };
    }
    const workerEnv = parseEnvText(form.workerEnvText);
    if (Object.keys(workerEnv).length > 0) {
      desiredState.worker.env = workerEnv;
    }
    if (form.topologyEnabled && form.workerNode.trim()) {
      desiredState.worker.node = form.workerNode.trim();
    }
    if (form.workerGpuDevice.trim()) {
      desiredState.worker.gpu_device = form.workerGpuDevice.trim();
    }
    if (form.topologyEnabled && form.workerAssignmentsEnabled) {
      const assignments = (Array.isArray(form.workerAssignments) ? form.workerAssignments : [])
        .map((assignment) => {
          const rendered = {
            node: String(assignment.node || "").trim(),
          };
          if (String(assignment.gpuDevice || "").trim()) {
            rendered.gpu_device = String(assignment.gpuDevice || "").trim();
          }
          return rendered;
        })
        .filter((assignment) => assignment.node);
      if (assignments.length > 0) {
        desiredState.worker.assignments = assignments;
      }
    }
    if (form.workerStorageEnabled) {
      desiredState.worker.storage = {
        size_gb: parseNumber(form.workerStorageSizeGb, 24),
        mount_path: form.workerStorageMountPath.trim() || "/naim/private",
      };
    }
  }

  const extraApps = (Array.isArray(form.extraApps) ? form.extraApps : [])
    .map((entry) => ({
      ...entry,
      name: String(entry?.name || "").trim(),
      image: String(entry?.image || "").trim(),
      node: String(entry?.node || "").trim(),
    }))
    .filter((entry) => entry.name || entry.image || entry.startValue || entry.envText || entry.node);

  const primaryApp = buildDesiredStateAppFromEntry(
    {
      enabled: Boolean(form.appEnabled),
      image: form.appImage,
      startType: form.appStartType,
      startValue: form.appStartValue,
      envText: form.appEnvText,
      node: form.topologyEnabled ? form.appNode : "",
      hostPort: form.appHostPort,
      containerPort: form.appContainerPort,
      volumeEnabled: form.appVolumeEnabled,
      volumeName: form.appVolumeName,
      volumeType: form.appVolumeType,
      volumeSizeGb: form.appVolumeSizeGb,
      volumeMountPath: form.appVolumeMountPath,
      volumeAccess: form.appVolumeAccess,
    },
    false,
  );

  if (extraApps.length > 0) {
    desiredState.apps = [];
    if (Boolean(form.appEnabled)) {
      desiredState.apps.push({ ...primaryApp, primary: true });
    }
    for (const entry of extraApps) {
      desiredState.apps.push(buildDesiredStateAppFromEntry(entry, true));
    }
    if (desiredState.apps.length === 0) {
      desiredState.apps.push({ enabled: false, name: "primary", primary: true, image: "" });
    }
  } else {
    desiredState.app = {
      enabled: Boolean(form.appEnabled),
    };
    if (form.appEnabled) {
      Object.assign(desiredState.app, primaryApp);
    }
  }

  if (form.postDeployScript.trim()) {
    desiredState.hooks = {
      post_deploy_script: form.postDeployScript.trim(),
    };
  }

  return desiredState;
}

const RESPONSE_FEATURES = [
  { key: "responseStreamingEnabled", name: "response_streaming_enabled", label: "Response streaming", defaultValue: true },
  { key: "actionExplanationsEnabled", name: "action_explanations_enabled", label: "Action explanations", defaultValue: false },
  { key: "thinkingEnabled", name: "thinking_enabled", label: "Thinking", defaultValue: false },
  { key: "reasoningSummariesEnabled", name: "reasoning_summaries_enabled", label: "Reasoning summaries", defaultValue: false },
];
const RESPONSE_SKILL_REQUIREMENT = "Public responses require Skills and an attached response Skill.";

function responseFeatureRequirements(form) {
  const publicRequirements = [];
  if (form?.responseProtocol !== "public-v1") {
    publicRequirements.push("Select public-v1 in Response protocol and diagnostics.");
  }
  const skillId = String(form?.responseSkillId || "").trim();
  if (!form?.skillsEnabled || !skillId || !(form.factorySkillIds || []).includes(skillId)) {
    publicRequirements.push(RESPONSE_SKILL_REQUIREMENT);
  }
  const thinkingRequirements = [];
  const summaryRequirements = [...publicRequirements];
  if (!form?.thinkingEnabled) {
    summaryRequirements.push("Reasoning summaries require thinking.");
  }
  // Only vLLM currently exposes and serializes runtime.reasoning_parser in this form.
  if (form?.runtimeEngine !== "vllm" || !String(form?.vllmReasoningParser || "").trim()) {
    summaryRequirements.push("Reasoning summaries require a runtime reasoning parser. Select vLLM and set Reasoning parser in Runtime tuning.");
    if (form?.responseProtocol === "public-v1") {
      thinkingRequirements.push("Public-v1 thinking requires a runtime reasoning parser. Select vLLM and set Reasoning parser in Runtime tuning.");
    }
  }
  return {
    responseStreamingEnabled: [],
    actionExplanationsEnabled: publicRequirements,
    thinkingEnabled: thinkingRequirements,
    reasoningSummariesEnabled: summaryRequirements,
  };
}

export function validatePlaneV2Form(form) {
  const errors = [];
  const warnings = [];
  const planeName = String(form?.planeName || "").trim();
  const topologyNodes = Array.isArray(form?.topologyNodes) ? form.topologyNodes : [];
  const enabledTopologyNodes = form?.topologyEnabled
    ? topologyNodes.filter(
        (node) =>
          String(node?.name || "").trim() ||
          String(node?.gpuMemoryText || "").trim() ||
          String(node?.executionMode || "").trim(),
      )
    : [];
  const topologyNodeNames = enabledTopologyNodes
    .map((node) => String(node.name || "").trim())
    .filter(Boolean);
  const duplicateTopologyNodeNames = topologyNodeNames.filter(
    (name, index) => topologyNodeNames.indexOf(name) !== index,
  );
  const workerAssignments = Array.isArray(form?.workerAssignments) ? form.workerAssignments : [];
  const enabledAssignments = form?.workerAssignmentsEnabled
    ? workerAssignments.filter(
        (assignment) =>
          String(assignment?.node || "").trim() || String(assignment?.gpuDevice || "").trim(),
      )
    : [];

  if (!planeName) {
    errors.push("Plane name is required.");
  }
  if (form?.planeMode === "llm") {
    if (form?.modelSourceType === "library" && !String(form?.modelRef || "").trim()) {
      errors.push("Model Library selection is required when model source type is library.");
    }
    if (form?.modelSourceType === "local" && !String(form?.modelPath || "").trim()) {
      errors.push("Local model path is required when model source type is local.");
    }
    if (
      (form?.modelSourceType === "huggingface" || form?.modelSourceType === "catalog") &&
      !String(form?.modelRef || "").trim()
    ) {
      errors.push("Model ref is required for catalog or huggingface sources.");
    }
    if (form?.modelSourceType === "url") {
      const hasPrimaryUrl = String(form?.modelUrl || "").trim();
      const additionalUrls = String(form?.modelUrls || "")
        .split("\n")
        .map((item) => item.trim())
        .filter(Boolean);
      if (!hasPrimaryUrl && additionalUrls.length === 0) {
        errors.push("At least one model URL is required for url sources.");
      }
    }
    if (form?.materializationMode === "prepare_on_worker") {
      if (!String(form?.materializationSourceNodeName || "").trim()) {
        errors.push("Source storage node is required for worker model preparation.");
      }
      if (
        !Array.isArray(form?.materializationSourcePaths) ||
        form.materializationSourcePaths.length === 0
      ) {
        errors.push("Source model paths are required for worker model preparation.");
      }
    }
  }
  if (form?.planeMode === "llm") {
    if (form?.voiceListenerEnabled) {
      if (!String(form?.voiceListenerWakePhrase || "").trim()) {
        errors.push("Voice Listener Wake Phrase is required.");
      }
      if (!String(form?.voiceListenerModelPath || "").trim()) {
        errors.push("Voice Listener requires a Whisper model.");
      }
    }
    if (form?.voiceMakerEnabled && !String(form?.voiceMakerModelPath || "").trim()) {
      errors.push("Voice Maker requires a TTS model.");
    }
    if (form?.runtimeEngine === "llama.cpp" && Number(form?.inferReplicas || 0) <= 0) {
      errors.push("Infer replicas must be a positive integer for llm planes.");
    }
    if (
      form?.runtimeEngine === "llama.cpp" &&
      Number(form?.workers || 0) % Number(form?.inferReplicas || 1) !== 0
    ) {
      errors.push("Workers must be divisible by infer replicas.");
    }
    if (!["llama.cpp", "vllm"].includes(form?.runtimeEngine)) {
      errors.push("Runtime engine must be llama.cpp or vllm for llm planes.");
    }
    if (
      form?.runtimeEngine === "vllm" &&
      !["local", "mp", "ray"].includes(form?.distributedBackend)
    ) {
      errors.push("vLLM backend must be local, mp, or ray.");
    }
    if (form?.runtimeEngine === "vllm" && Number(form?.tensorParallelSize || 0) <= 0) {
      errors.push("Tensor parallel size must be a positive integer.");
    }
    if (form?.runtimeEngine === "vllm" && Number(form?.pipelineParallelSize || 0) <= 0) {
      errors.push("Pipeline parallel size must be a positive integer.");
    }
    if (
      form?.runtimeEngine === "vllm" &&
      form?.vllmEnableAutoToolChoice &&
      !String(form?.vllmToolCallParser || "").trim()
    ) {
      errors.push("vLLM auto tool choice requires a tool-call parser.");
    }
    if (
      form?.runtimeEngine === "vllm" &&
      form?.vllmTunedConfigEnabled &&
      !String(form?.vllmTunedConfigFolder || "").trim()
    ) {
      errors.push("vLLM MoE tuned config folder is required when MoE tuning is enabled.");
    }
    if (
      form?.runtimeEngine === "vllm" &&
      form?.vllmMtpEnabled &&
      parseNumber(form?.vllmMtpTokens, 0) < 1
    ) {
      errors.push("vLLM MTP token count must be at least 1.");
    }
    if (form?.runtimeEngine === "vllm" && form?.vllmPrefixCachingEnabled) {
      const unit = Number(form?.vllmPrefixMatchUnit);
      if (!Number.isInteger(unit) || unit < 0 || unit > 65536) {
        errors.push("vLLM prefix match unit must be a whole number from 0 to 65536.");
      }
    }
    if (
      form?.runtimeEngine === "vllm" &&
      !form?.vllmTunedConfigEnabled &&
      String(form?.vllmQuantization || "").trim().toLowerCase().includes("fp8")
    ) {
      warnings.push("vLLM FP8 MoE planes should use a tuned config folder generated on the target GPU.");
    }
  }
  if (form?.shareMode === "exclusive" && Number(form?.gpuFraction) !== 1) {
    errors.push("Exclusive share mode requires GPU fraction equal to 1.0.");
  }
  if (form?.appEnabled && !String(form?.appImage || "").trim()) {
    errors.push("App image is required when app is enabled.");
  }
  const extraApps = Array.isArray(form?.extraApps) ? form.extraApps : [];
  for (const entry of extraApps) {
    if (!String(entry?.name || "").trim()) {
      errors.push("Each additional app must have a name.");
    }
    if (!String(entry?.image || "").trim()) {
      errors.push(`Additional app '${String(entry?.name || "").trim() || "unnamed"}' requires an image.`);
    }
  }
  const duplicateExtraAppNames = extraApps
    .map((entry) => String(entry?.name || "").trim())
    .filter(Boolean)
    .filter((name, index, values) => values.indexOf(name) !== index);
  if (duplicateExtraAppNames.length > 0) {
    errors.push("Additional app names must be unique.");
  }
  if (extraApps.length > 0 && !form?.appEnabled) {
    warnings.push("Additional app containers are configured while the primary app is disabled.");
  }
  if (form?.planeMode === "compute") {
    if (!String(form?.workerImage || "").trim()) {
      errors.push("Worker image is required for compute planes.");
    }
    if (!String(form?.workerStartValue || "").trim()) {
      errors.push("Worker start is required for compute planes.");
    }
  }
  if (form?.topologyEnabled) {
    if (enabledTopologyNodes.length === 0) {
      errors.push("At least one topology node is required when custom topology is enabled.");
    }
    if (enabledTopologyNodes.some((node) => !String(node?.name || "").trim())) {
      errors.push("Each topology node row must have a node name.");
    }
    if (duplicateTopologyNodeNames.length > 0) {
      errors.push("Topology node names must be unique.");
    }
  }
  if (form?.workerAssignmentsEnabled) {
    if (enabledAssignments.length !== Number(form?.workers || 0)) {
      errors.push("Worker assignments count must match the number of workers.");
    }
    if (enabledAssignments.some((assignment) => !String(assignment?.node || "").trim())) {
      errors.push("Each worker assignment must include a node name.");
    }
  }
  if (
    form?.placementMode === "manual" &&
    !String(form?.workerGpuDevice || "").trim() &&
    enabledAssignments.length === 0
  ) {
    errors.push(
      "Manual placement requires either a default worker GPU device or per-worker assignments.",
    );
  }

  const referencedNodes = [
    String(form?.executionNode || "").trim(),
    String(form?.inferNode || "").trim(),
    String(form?.workerNode || "").trim(),
    String(form?.appNode || "").trim(),
    ...extraApps.map((entry) => String(entry?.node || "").trim()),
    ...enabledAssignments.map((assignment) => String(assignment.node || "").trim()),
  ].filter(Boolean);

  if (!String(form?.executionNode || "").trim()) {
    errors.push("Execution node is required.");
  }
  if (form?.appHostEnabled && !form?.appEnabled) {
    errors.push("External app host requires the app container to be enabled.");
  }
  if (form?.appHostEnabled && !String(form?.appHostAddress || "").trim()) {
    errors.push("External app host address is required.");
  }
  if (form?.appHostEnabled && form?.appHostAuthMode === "ssh-key" &&
      !String(form?.appHostSshKeyPath || "").trim()) {
    errors.push("External app host SSH key path is required.");
  }
  if (form?.appHostEnabled && form?.appHostAuthMode === "password") {
    if (!String(form?.appHostUsername || "").trim() || !String(form?.appHostPassword || "").trim()) {
      errors.push("External app host username and password are required together.");
    }
  }
  if (form?.topologyEnabled && topologyNodeNames.length > 0) {
    const unknownNodes = referencedNodes.filter((name) => !topologyNodeNames.includes(name));
    if (unknownNodes.length > 0) {
      errors.push(`Referenced nodes are missing from topology: ${[...new Set(unknownNodes)].join(", ")}`);
    }
  }

  if (form?.workerAssignmentsEnabled && !form?.topologyEnabled) {
    warnings.push("Per-worker assignments are easier to reason about when custom topology is enabled.");
  }
  if (form?.planeMode === "llm") {
    const requirements = responseFeatureRequirements(form);
    const responseErrors = new Set();
    for (const feature of RESPONSE_FEATURES) {
      if (form[feature.key] !== undefined && typeof form[feature.key] !== "boolean") {
        responseErrors.add(`${feature.label} must be a boolean.`);
      }
      if (form[feature.key] === true) {
        requirements[feature.key].forEach((message) => responseErrors.add(message));
      }
    }
    if (form.responseProtocol === "public-v1" &&
        requirements.actionExplanationsEnabled.includes(RESPONSE_SKILL_REQUIREMENT)) {
      responseErrors.add(RESPONSE_SKILL_REQUIREMENT);
    }
    errors.push(...responseErrors);
  }
  if (!form?.skillsEnabled && Array.isArray(form?.factorySkillIds) && form.factorySkillIds.length > 0) {
    warnings.push("Selected Skills Factory records are ignored until Skills is enabled.");
  }
  if (form?.securedConnectionEnabled &&
      (!Array.isArray(form?.securedConnectionUserIds) || form.securedConnectionUserIds.length === 0)) {
    errors.push("Secured Connection requires at least one selected User Storage user.");
  }
  if (!form?.browsingEnabled && form?.browserSessionEnabled) {
    warnings.push("Browser sessions are ignored until Isolated Browsing is enabled.");
  }
  if (form?.knowledgeEnabled &&
      (!Array.isArray(form?.selectedKnowledgeIds) || form.selectedKnowledgeIds.length === 0)) {
    warnings.push("Knowledge Base is enabled without selected knowledge records.");
  }
  if (form?.appEnabled && !String(form?.appStartValue || "").trim()) {
    warnings.push("App start is empty. The app container will rely on its image default command.");
  }
  for (const entry of extraApps) {
    if (!String(entry?.startValue || "").trim()) {
      warnings.push(
        `Additional app '${String(entry?.name || "").trim() || "unnamed"}' start is empty. The container will rely on its image default command.`,
      );
    }
  }

  return { errors, warnings };
}

export function updatePlaneDialogForm(setDialog, update) {
  setDialog((current) => {
    const nextForm =
      typeof update === "function" ? update(current.form || buildNewPlaneFormState()) : update;
    return {
      ...current,
      form: nextForm,
      text: JSON.stringify(buildDesiredStateV2FromForm(nextForm), null, 2),
      error: "",
    };
  });
}

function SectionHeader({ title, description }) {
  return (
    <div className="plane-form-section-header">
      <div className="section-label">{title}</div>
      {description ? <p className="plane-form-section-copy">{description}</p> : null}
    </div>
  );
}

function AdvancedSection({ title, description, defaultOpen = false, children }) {
  return (
    <details className="plane-advanced-section" open={defaultOpen}>
      <summary className="plane-advanced-summary">
        <span>{title}</span>
      </summary>
      <div className="plane-advanced-body">
        {description ? <p className="plane-form-section-copy">{description}</p> : null}
        {children}
      </div>
    </details>
  );
}

function FieldHint({ message, severity = "error", id }) {
  if (!message) {
    return null;
  }
  return <div id={id} className={`field-hint is-${severity}`}>{message}</div>;
}

function InfoLabel({ children, info, htmlFor, className = "field-label-title" }) {
  return (
    <span className={className}>
      {htmlFor ? <span>{children}</span> : children}
      {info ? (
        <span className="field-info" tabIndex={0} aria-label={info}>
          i
          <span className="field-info-tooltip" role="tooltip">
            {info}
          </span>
        </span>
      ) : null}
    </span>
  );
}

function FieldTitle({ title, info, htmlFor }) {
  return (
    <label className="field-label" htmlFor={htmlFor}>
      <InfoLabel info={info}>{title}</InfoLabel>
    </label>
  );
}

function FeatureToggle({ title, info, active, disabled = false, disabledLabel, onToggle }) {
  const stateLabel = disabled ? disabledLabel || "Unavailable" : active ? "Enabled" : "Disabled";
  return (
    <button
      className={`plane-feature-toggle${active ? " is-active" : ""}${disabled ? " is-disabled" : ""}`}
      type="button"
      onClick={onToggle}
      disabled={disabled}
      aria-pressed={active}
    >
      <span className="plane-feature-toggle-head">
        <InfoLabel info={info} className="field-label-inline">{title}</InfoLabel>
      </span>
      <span className="plane-feature-toggle-state">{stateLabel}</span>
    </button>
  );
}

function ModelLibraryPicker({ items, selectedPath, onSelect }) {
  const rows = Array.isArray(items) ? items : [];
  if (rows.length === 0) {
    return <FieldHint message="Model Library is empty. Discover or download a model first." severity="warning" />;
  }
  return (
    <div className="model-library-picker">
      <div className="model-library-picker-head">
        <div>Name</div>
        <div>Path</div>
        <div>Summary</div>
      </div>
      <div className="model-library-picker-body">
        {rows.map((item) => {
          const isSelected = selectedPath === item.path;
          return (
            <button
              key={item.path}
              className={`model-library-picker-row${isSelected ? " is-selected" : ""}`}
              type="button"
              onClick={() => onSelect(item)}
            >
              <strong>{item.name || item.path?.split("/").pop() || "model"}</strong>
              <span>{item.path}</span>
              <span>{item.kind || "artifact"}{item.size_bytes ? ` / ${Math.round(item.size_bytes / (1024 * 1024))} MiB` : ""}</span>
            </button>
          );
        })}
      </div>
    </div>
  );
}

function SectionMeta({ children }) {
  if (!children) {
    return null;
  }
  return <div className="plane-form-section-meta">{children}</div>;
}

function SectionActions({ children }) {
  return <div className="plane-form-section-actions">{children}</div>;
}

function hostName(host) {
  return String(host?.node_name || host?.nodeName || host?.name || "").trim();
}

function findHost(hostdHosts, nodeName) {
  return (Array.isArray(hostdHosts) ? hostdHosts : []).find((host) => hostName(host) === nodeName) || null;
}

function hostRoles(host) {
  const roles = [];
  if (Array.isArray(host?.roles)) {
    roles.push(...host.roles);
  }
  if (Array.isArray(host?.capabilities?.roles)) {
    roles.push(...host.capabilities.roles);
  }
  if (host?.role) {
    roles.push(host.role);
  }
  if (host?.derived_role) {
    roles.push(host.derived_role);
  }
  if (host?.storage_role_enabled) {
    roles.push("storage");
  }
  if (host?.is_worker || host?.worker) {
    roles.push("Worker");
  }
  if (host?.is_storage || host?.storage) {
    roles.push("Storage");
  }
  return roles.map((role) => String(role || "").trim().toLowerCase()).filter(Boolean);
}

function hostGpuCount(host) {
  const candidates = [
    host?.gpu_count,
    host?.gpuCount,
    host?.resources?.gpu_count,
    host?.telemetry?.gpu_count,
    host?.host?.gpu_count,
  ];
  for (const value of candidates) {
    const number = Number(value);
    if (Number.isFinite(number)) {
      return number;
    }
  }
  if (Array.isArray(host?.gpus)) {
    return host.gpus.length;
  }
  if (Array.isArray(host?.telemetry?.gpus)) {
    return host.telemetry.gpus.length;
  }
  return 0;
}

function hostConnected(host) {
  if (!host) {
    return false;
  }
  const state = String(host.state || host.status || host.health || "").toLowerCase();
  const sessionState = String(host.session_state || "").toLowerCase();
  if (
    ["offline", "missing", "stale", "critical", "error"].includes(state) ||
    ["offline", "missing", "stale", "disconnected", "expired"].includes(sessionState)
  ) {
    return false;
  }
  return (
    host.connected === true ||
    host.ready === true ||
    state === "connected" ||
    state === "ready" ||
    state === "online" ||
    sessionState === "connected" ||
    Boolean(host.last_seen_at || host.updated_at || host.last_heartbeat_at || host.last_session_at)
  );
}

function peerLinkIsDirect(peerLinks, leftNode, rightNode) {
  const items = Array.isArray(peerLinks?.items) ? peerLinks.items : Array.isArray(peerLinks) ? peerLinks : [];
  return items.some((item) => {
    const text = JSON.stringify(item || {}).toLowerCase();
    if (!text.includes(leftNode.toLowerCase()) || !text.includes(rightNode.toLowerCase())) {
      return false;
    }
    return (
      item?.same_lan === true ||
      item?.bidirectional === true ||
      String(item?.state || item?.status || item?.link_state || "").toLowerCase() === "direct"
    );
  });
}

function buildLtCypherPreflight({ form, modelLibraryItems, hostdHosts, peerLinks }) {
  const results = [];
  const push = (key, label, passed, detail) => {
    results.push({ key, label, passed, detail });
  };
  const executionNode = normalizeNodeName(form.executionNode) || chooseDefaultPlaneNode(hostdHosts, "execution");
  const selectedModel =
    (Array.isArray(modelLibraryItems) ? modelLibraryItems : []).find((item) => item.path === form.modelPath) ||
    findLtCypherModelItem(modelLibraryItems);
  const sourceNode =
    normalizeNodeName(selectedModel?.node_name) ||
    normalizeNodeName(form.materializationSourceNodeName) ||
    chooseDefaultPlaneNode(hostdHosts, "storage");
  const executionHost = findHost(hostdHosts, executionNode);
  const storageHost = findHost(hostdHosts, sourceNode);
  const selectedFormat = inferModelFormat(selectedModel);
  const selectedQuantization = inferModelQuantization(selectedModel);
  const image = String(form.appImage || "").trim();
  const imageTag = image.startsWith(LT_CYPHER_HARBOR_IMAGE_PREFIX)
    ? image.slice(LT_CYPHER_HARBOR_IMAGE_PREFIX.length)
    : "";
  push("controller", "Controller reachable", true, "The operator UI has an active API session.");
  push(
    "execution-node",
    `Execution node ${executionNode} online`,
    hostConnected(executionHost),
    executionHost
      ? `state=${executionHost.state || executionHost.status || "seen"}, roles=${hostRoles(executionHost).join(",") || "n/a"}, gpus=${hostGpuCount(executionHost)}`
      : `${executionNode} is not present in /api/v1/hostd/hosts`,
  );
  push(
    "storage-node",
    `Storage node ${sourceNode} online`,
    hostConnected(storageHost) && hostHasStorageCapability(storageHost),
    storageHost
      ? `state=${storageHost.state || storageHost.status || "seen"}, roles=${hostRoles(storageHost).join(",") || "n/a"}`
      : `${sourceNode} is not present in /api/v1/hostd/hosts`,
  );
  push(
    "placement-link",
    executionNode === sourceNode ? "Single-node placement" : `${executionNode} <-> ${sourceNode} direct link`,
    executionNode === sourceNode || peerLinkIsDirect(peerLinks, executionNode, sourceNode),
    executionNode === sourceNode
      ? "Model storage and plane runtime are colocated on the same node."
      : peerLinkIsDirect(peerLinks, executionNode, sourceNode)
        ? "Fresh bidirectional LAN peer link is available."
        : "No fresh direct peer link in dashboard peer_links.",
  );
  push(
    "model",
    `Qwen3.6-35B-A3B Q8 model readable on ${sourceNode}`,
    Boolean(selectedModel) &&
      String(selectedModel?.node_name || form.materializationSourceNodeName || "") === sourceNode &&
      selectedFormat === "gguf" &&
      selectedQuantization === "Q8_0" &&
      modelLibraryPaths(selectedModel).length > 0,
    selectedModel
      ? `${selectedModel.name || selectedModel.model_id || selectedModel.path} / ${selectedFormat || "unknown"} / ${selectedQuantization}`
      : "Model Library does not contain Qwen3.6-35B-A3B Q8.",
  );
  push(
    "image",
    "Harbor image is immutable",
    image.startsWith(LT_CYPHER_HARBOR_IMAGE_PREFIX) &&
      Boolean(imageTag) &&
      !["<git-sha>", "latest", "dev"].includes(imageTag),
    image || "Image is empty.",
  );
  return results;
}

function TopologyNodeRows({ nodes, disabled, onChange }) {
  const items = Array.isArray(nodes) ? nodes : [];

  function updateNode(index, key, value) {
    onChange((current) =>
      current.map((item, itemIndex) =>
        itemIndex === index ? { ...item, [key]: value } : item,
      ),
    );
  }

  function addNode() {
    onChange((current) => [
      ...current,
      { name: "", executionMode: "mixed", gpuMemoryText: "" },
    ]);
  }

  function removeNode(index) {
    onChange((current) => current.filter((_, itemIndex) => itemIndex !== index));
  }

  return (
    <div className="plane-form-rows">
      {items.map((node, index) => (
        <div className="plane-form-row" key={`topology-node-${index}`}>
          <input
            className="text-input"
            placeholder="Node name"
            value={node.name}
            onChange={(event) => updateNode(index, "name", event.target.value)}
            disabled={disabled}
          />
          <select
            className="text-input"
            value={node.executionMode}
            onChange={(event) => updateNode(index, "executionMode", event.target.value)}
            disabled={disabled}
          >
            <option value="mixed">mixed</option>
            <option value="infer-only">infer-only</option>
            <option value="worker-only">worker-only</option>
          </select>
          <input
            className="text-input"
            placeholder="gpu0=24576,gpu1=24576"
            value={node.gpuMemoryText}
            onChange={(event) => updateNode(index, "gpuMemoryText", event.target.value)}
            disabled={disabled}
          />
          <button
            className="ghost-button"
            type="button"
            onClick={() => removeNode(index)}
            disabled={disabled}
          >
            Remove
          </button>
        </div>
      ))}
      <button className="ghost-button" type="button" onClick={addNode} disabled={disabled}>
        Add node
      </button>
    </div>
  );
}

function WorkerAssignmentRows({ assignments, disabled, onChange }) {
  const items = Array.isArray(assignments) ? assignments : [];

  function updateAssignment(index, key, value) {
    onChange((current) =>
      current.map((item, itemIndex) =>
        itemIndex === index ? { ...item, [key]: value } : item,
      ),
    );
  }

  function addAssignment() {
    onChange((current) => [...current, { node: "", gpuDevice: "" }]);
  }

  function removeAssignment(index) {
    onChange((current) => current.filter((_, itemIndex) => itemIndex !== index));
  }

  return (
    <div className="plane-form-rows">
      {items.map((assignment, index) => (
        <div className="plane-form-row" key={`worker-assignment-${index}`}>
          <input
            className="text-input"
            placeholder="Node name"
            value={assignment.node}
            onChange={(event) => updateAssignment(index, "node", event.target.value)}
            disabled={disabled}
          />
          <input
            className="text-input"
            placeholder="GPU device"
            value={assignment.gpuDevice}
            onChange={(event) => updateAssignment(index, "gpuDevice", event.target.value)}
            disabled={disabled}
          />
          <button
            className="ghost-button"
            type="button"
            onClick={() => removeAssignment(index)}
            disabled={disabled}
          >
            Remove
          </button>
        </div>
      ))}
      <button className="ghost-button" type="button" onClick={addAssignment} disabled={disabled}>
        Add assignment
      </button>
    </div>
  );
}

export function PlaneV2FormBuilder({
  dialog,
  setDialog,
  languageOptions,
  modelLibraryItems = [],
  skillsFactoryItems = [],
  skillsFactoryGroups = [],
  userStorageItems = [],
  hostdHosts = [],
  peerLinks = null,
  showValidation = false,
  onResetLtCypherDeployment,
}) {
  const form = dialog.form || buildNewPlaneFormState();
  const responseRequirements = responseFeatureRequirements(form);
  const rawValidation = validatePlaneV2Form(form);
  const validation = showValidation ? rawValidation : { errors: [], warnings: [] };
  const [ltCypherPreflight, setLtCypherPreflight] = useState(null);
  const [factorySkillFilter, setFactorySkillFilter] = useState("");
  const [securedUserFilter, setSecuredUserFilter] = useState("");
  const [knowledgeSelectorOpen, setKnowledgeSelectorOpen] = useState(false);
  const [selectedFactoryGroupPath, setSelectedFactoryGroupPath] = useState("");
  const [expandedFactoryGroupPaths, setExpandedFactoryGroupPaths] = useState([""]);
  const topologyNodes = Array.isArray(form.topologyNodes) ? form.topologyNodes : [];
  const activeTopologyNodes = topologyNodes.filter((node) => String(node?.name || "").trim());
  const workerAssignments = Array.isArray(form.workerAssignments) ? form.workerAssignments : [];
  const activeAssignments = workerAssignments.filter(
    (assignment) => String(assignment?.node || "").trim() || String(assignment?.gpuDevice || "").trim(),
  );
  const nodeOptionsListId = buildNodeInputListId("hostd");
  const defaultExecutionNode = chooseDefaultPlaneNode(hostdHosts, "execution");
  const defaultStorageNode = chooseDefaultPlaneNode(hostdHosts, "storage");
  const topologySummary =
    activeTopologyNodes.length > 0
      ? `${activeTopologyNodes.length} node(s), ${activeTopologyNodes.filter((node) => node.executionMode === "worker-only").length} worker-only, ${activeTopologyNodes.filter((node) => node.executionMode === "infer-only").length} infer-only`
      : "No topology nodes configured.";
  const assignmentSummary = `${activeAssignments.length} assignment row(s) for ${Number(form.workers || 0)} worker(s).`;

  function firstMatching(items, fragments) {
    return items.find((item) => fragments.some((fragment) => item.includes(fragment))) || "";
  }

  function fieldError(...fragments) {
    return firstMatching(validation.errors, fragments);
  }

  function fieldWarning(...fragments) {
    return firstMatching(validation.warnings, fragments);
  }

  function inputClassName(invalid) {
    return invalid ? "text-input is-invalid" : "text-input";
  }

  const prefixMatchUnitError = fieldError(
    "vLLM prefix match unit must be a whole number",
  );

  function bindText(key) {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const next = {
          ...current,
          [key]: event.target.value,
        };
        if (key === "planeName") {
          return syncDerivedPlaneFields(next);
        }
        if (key === "servedModelName") {
          next.servedModelNameManual = true;
        }
        if (key === "serverName") {
          next.serverNameManual = true;
        }
        return next;
      });
  }

  function bindNumber(key) {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => ({
        ...current,
        [key]: event.target.value,
      }));
  }

  function bindShareMode() {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const nextShareMode = event.target.value;
        return {
          ...current,
          shareMode: nextShareMode,
          gpuFraction: normalizeShareModeGpuFraction(nextShareMode, current.gpuFraction),
        };
      });
  }

  function bindCheck(key) {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const next = {
          ...current,
          [key]: event.target.checked,
        };
        if (key === "appEnabled" && event.target.checked && !next.appNode && next.topologyEnabled) {
          next.appNode = next.inferNode || next.workerNode || "";
        }
        if (key === "appHostEnabled" && !event.target.checked) {
          next.appHostAddress = "";
          next.appHostSshKeyPath = "";
          next.appHostUsername = "";
          next.appHostPassword = "";
        }
        if (key === "vllmTunedConfigEnabled" && event.target.checked && !next.vllmTunedConfigFolder) {
          next.vllmTunedConfigFolder = deriveVllmTunedConfigFolder(next.planeName);
        }
        return next;
      });
  }

  function updateExtraApp(index, updater) {
    updatePlaneDialogForm(setDialog, (current) => {
      const extraApps = Array.isArray(current.extraApps) ? [...current.extraApps] : [];
      if (index < 0 || index >= extraApps.length) {
        return current;
      }
      extraApps[index] =
        typeof updater === "function" ? updater(extraApps[index]) : { ...extraApps[index], ...updater };
      return {
        ...current,
        extraApps,
      };
    });
  }

  function addExtraApp() {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      extraApps: [
        ...(Array.isArray(current.extraApps) ? current.extraApps : []),
        buildExtraAppState({
          name: `app-${(Array.isArray(current.extraApps) ? current.extraApps.length : 0) + 1}`,
          node:
            current.topologyEnabled ? current.appNode || current.inferNode || current.workerNode || "" : "",
        }),
      ],
    }));
  }

  function removeExtraApp(index) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      extraApps: (Array.isArray(current.extraApps) ? current.extraApps : []).filter(
        (_, itemIndex) => itemIndex !== index,
      ),
    }));
  }

  function bindPlaneMode() {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const nextPlaneMode = event.target.value;
        return syncDerivedPlaneFields({
          ...current,
          planeMode: nextPlaneMode,
          skillsEnabled: nextPlaneMode === "llm" ? current.skillsEnabled : false,
          browsingEnabled: nextPlaneMode === "llm" ? current.browsingEnabled : false,
          knowledgeEnabled: nextPlaneMode === "llm" ? current.knowledgeEnabled : false,
          voiceListenerEnabled: nextPlaneMode === "llm" ? current.voiceListenerEnabled : false,
          voiceMakerEnabled: nextPlaneMode === "llm" ? current.voiceMakerEnabled : false,
          browserSessionEnabled:
            nextPlaneMode === "llm" ? current.browserSessionEnabled : false,
        });
      });
  }

  function toggleFeature(key) {
    return () =>
      updatePlaneDialogForm(setDialog, (current) => {
        const nextValue = !current[key];
        const next = {
          ...current,
          [key]: nextValue,
        };
        if (key === "browsingEnabled" && !nextValue) {
          next.browserSessionEnabled = false;
        }
        if (key === "knowledgeEnabled" && nextValue) {
          window.setTimeout(() => setKnowledgeSelectorOpen(true), 0);
        }
        return next;
      });
  }

  function toggleKnowledgeSelection(knowledgeId) {
    if (!knowledgeId) {
      return;
    }
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(
        Array.isArray(current.selectedKnowledgeIds) ? current.selectedKnowledgeIds : [],
      );
      if (currentIds.has(knowledgeId)) {
        currentIds.delete(knowledgeId);
      } else {
        currentIds.add(knowledgeId);
      }
      return {
        ...current,
        selectedKnowledgeIds: [...currentIds],
      };
    });
  }

  function selectKnowledgeIds(knowledgeIds) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(
        Array.isArray(current.selectedKnowledgeIds) ? current.selectedKnowledgeIds : [],
      );
      for (const knowledgeId of knowledgeIds) {
        if (knowledgeId) {
          currentIds.add(knowledgeId);
        }
      }
      return {
        ...current,
        selectedKnowledgeIds: [...currentIds],
      };
    });
  }

  function unselectKnowledgeIds(knowledgeIds) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(
        Array.isArray(current.selectedKnowledgeIds) ? current.selectedKnowledgeIds : [],
      );
      for (const knowledgeId of knowledgeIds) {
        currentIds.delete(knowledgeId);
      }
      return {
        ...current,
        selectedKnowledgeIds: [...currentIds],
      };
    });
  }

  function resetDerivedField(key) {
    updatePlaneDialogForm(setDialog, (current) => {
      if (key === "servedModelName") {
        return syncDerivedPlaneFields({
          ...current,
          servedModelNameManual: false,
        });
      }
      if (key === "serverName") {
        return syncDerivedPlaneFields({
          ...current,
          serverNameManual: false,
        });
      }
      return current;
    });
  }

  function selectLocalModel(item) {
    updatePlaneDialogForm(setDialog, (current) => {
      const planeName = String(current.planeName || "").trim();
      const fallbackName = item?.name || item?.path?.split("/").pop() || planeName || "model";
      const sourceFormat = inferModelFormat(item);
      const sourceQuantization = inferModelQuantization(item);
      // A model directory (safetensors, FP8) is served by vLLM as it is;
      // only GGUF and other files go through llama.cpp.
      const modelDirectory = sourceFormat === "model-directory";
      return {
        ...current,
        ...(modelDirectory
          ? { runtimeEngine: "vllm", distributedBackend: "mp", inferReplicas: 1 }
          : {}),
        modelSourceType: "library",
        modelPath: item?.path || "",
        modelRef: item?.model_id || item?.name || item?.path || "",
        materializationMode: "prepare_on_worker",
        materializationLocalPath: item?.path || "",
        materializationSourceNodeName: item?.node_name || "",
        materializationSourcePaths: Array.isArray(item?.paths) ? item.paths : [],
        materializationSourceFormat: sourceFormat || "",
        materializationSourceQuantization: sourceQuantization,
        materializationDesiredOutputFormat: modelDirectory ? "model-directory" : "gguf",
        modelQuantization: sourceQuantization,
        modelKeepSource: false,
        modelWritebackEnabled: true,
        modelWritebackIfMissing: true,
        modelWritebackTargetNodeName: item?.node_name || "",
        servedModelName: current.servedModelNameManual
          ? current.servedModelName
          : fallbackName.replace(/\s+/g, "-").toLowerCase(),
      };
    });
  }

  function selectVoiceListenerModel(item) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      voiceListenerModelPath: item?.path || "",
      voiceListenerModelRef: item?.model_id || item?.name || item?.path || "whisper",
      voiceListenerModelNodeName: item?.node_name || "",
      voiceListenerModelPaths: Array.isArray(item?.paths) ? item.paths : [],
      voiceListenerModelMountPath: whisperModelMountPath(item),
    }));
  }

  function selectVoiceMakerModel(item) {
    const itemText = normalizeSearchText(
      [item?.name, item?.model_id, item?.path, item?.format].join(" "),
    );
    const legacyOmniVoice = itemText.includes("omnivoice");
    updateForm({
      voiceMakerModelPath: item?.path || "",
      voiceMakerModelRef: item?.model_id || item?.name || item?.path || (legacyOmniVoice ? "omnivoice" : "qwen3-tts"),
      voiceMakerModelNodeName: item?.node_name || "",
      voiceMakerModelPaths: Array.isArray(item?.paths) ? item.paths : [],
      voiceMakerEngine: legacyOmniVoice ? "omnivoice" : VOICE_MAKER_DEFAULT_ENGINE,
      voiceMakerModelMountPath: legacyOmniVoice ? "/models/omnivoice" : VOICE_MAKER_DEFAULT_MOUNT_PATH,
    });
  }

  function updateTopologyNodes(update) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      topologyNodes:
        typeof update === "function" ? update(current.topologyNodes || []) : update,
    }));
  }

  function updateWorkerAssignments(update) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      workerAssignments:
        typeof update === "function" ? update(current.workerAssignments || []) : update,
    }));
  }

  function enableSingleHostLayout() {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      executionNode: chooseDefaultPlaneNode(hostdHosts, "execution"),
      topologyEnabled: false,
      topologyNodes: [],
      inferNode: "",
      workerNode: "",
      appNode: "",
      workerAssignmentsEnabled: false,
      workerAssignments: [],
    }));
  }

  function generateSplitHostLayout() {
    updatePlaneDialogForm(setDialog, (current) => {
      const workerCount = Math.max(1, Number(current.workers || 1));
      const topologyNodesValue = [
        { name: "infer-hostd", executionMode: "infer-only", gpuMemoryText: "" },
        ...Array.from({ length: workerCount }, (_, index) => ({
          name: `worker-hostd-${String.fromCharCode(97 + index)}`,
          executionMode: "worker-only",
          gpuMemoryText: "0=24576",
        })),
      ];
      const assignmentsValue = Array.from({ length: workerCount }, (_, index) => ({
        node: `worker-hostd-${String.fromCharCode(97 + index)}`,
        gpuDevice: "0",
      }));
      return {
        ...current,
        runtimeEngine: "llama.cpp",
        inferReplicas: workerCount,
        executionNode: "infer-hostd",
        topologyEnabled: true,
        topologyNodes: topologyNodesValue,
        inferNode: "infer-hostd",
        workerNode: "",
        appNode: current.appEnabled ? "infer-hostd" : current.appNode,
        workerAssignmentsEnabled: true,
        workerAssignments: assignmentsValue,
      };
    });
  }

  function matchAssignmentsToWorkers() {
    updateWorkerAssignments((currentAssignments) => {
      const workerCount = Math.max(1, Number(form.workers || 1));
      const items = Array.isArray(currentAssignments) ? currentAssignments : [];
      if (items.length === workerCount) {
        return items;
      }
      if (items.length > workerCount) {
        return items.slice(0, workerCount);
      }
      return [
        ...items,
        ...Array.from({ length: workerCount - items.length }, () => ({
          node: form.workerNode || "",
          gpuDevice: form.workerGpuDevice || "",
        })),
      ];
    });
  }

  function toggleFactorySkill(skillId) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = Array.isArray(current.factorySkillIds) ? current.factorySkillIds : [];
      return {
        ...current,
        factorySkillIds: currentIds.includes(skillId)
          ? currentIds.filter((item) => item !== skillId)
          : [...currentIds, skillId],
      };
    });
  }

  function toggleSecuredConnectionUser(userId) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = Array.isArray(current.securedConnectionUserIds)
        ? current.securedConnectionUserIds
        : [];
      return {
        ...current,
        securedConnectionUserIds: currentIds.includes(userId)
          ? currentIds.filter((item) => item !== userId)
          : [...currentIds, userId],
      };
    });
  }

  function applyLtCypherPreset() {
    updatePlaneDialogForm(setDialog, (current) =>
      applyLtCypherPresetToForm(current, modelLibraryItems, hostdHosts),
    );
    setLtCypherPreflight(null);
  }

  function runLtCypherPreflight() {
    setLtCypherPreflight(
      buildLtCypherPreflight({
        form,
        modelLibraryItems,
        hostdHosts,
        peerLinks,
      }),
    );
  }

  function applyFactoryGroupSelection(groupPath, nextSelected) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(Array.isArray(current.factorySkillIds) ? current.factorySkillIds : []);
      for (const skillId of collectGroupSkillIds(skillsFactoryItems, groupPath)) {
        if (nextSelected) {
          currentIds.add(skillId);
        } else {
          currentIds.delete(skillId);
        }
      }
      return {
        ...current,
        factorySkillIds: [...currentIds],
      };
    });
  }

  const filteredFactorySkills = filterPlaneSelectableSkills(
    skillsFactoryItems,
    factorySkillFilter,
    selectedFactoryGroupPath,
  );
  const filteredSecuredUsers = filterUserStorageItems(userStorageItems, securedUserFilter);
  const factoryGroupTree = buildSkillsFactoryGroupTree(skillsFactoryItems, skillsFactoryGroups);
  const factoryTreePaths = collectSkillsFactoryTreePaths(factoryGroupTree);
  const whisperModelLibraryItems = (Array.isArray(modelLibraryItems) ? modelLibraryItems : [])
    .filter(isWhisperModelLibraryItem);
  const omniVoiceModelLibraryItems = (Array.isArray(modelLibraryItems) ? modelLibraryItems : [])
    .filter(isOmniVoiceModelLibraryItem);
  const expandedFactoryGroupPathSet = new Set(expandedFactoryGroupPaths);

  function renderFactoryGroupNode(node) {
    const isExpanded = expandedFactoryGroupPathSet.has(node.path || "");
    const hasChildren = node.children.length > 0;
    return (
      <div className="skills-factory-group-node" key={node.path || "__root__"}>
        <div className="skills-factory-group-row">
          <button
            className={`ghost-button compact-button skills-factory-group-toggle ${isExpanded ? "is-expanded" : ""}`}
            type="button"
            disabled={!hasChildren}
            onClick={() =>
              setExpandedFactoryGroupPaths((current) => {
                const next = new Set(Array.isArray(current) ? current : [""]);
                if (next.has(node.path || "")) {
                  next.delete(node.path || "");
                } else {
                  next.add(node.path || "");
                }
                return [...next];
              })
            }
            aria-label={isExpanded ? `Collapse ${node.label}` : `Expand ${node.label}`}
          >
            <span className="skills-factory-group-toggle-glyph">{hasChildren ? "▾" : "•"}</span>
          </button>
          <button
            className={`ghost-button skills-factory-group-button ${selectedFactoryGroupPath === node.path ? "is-active" : ""}`}
            type="button"
            onClick={() => setSelectedFactoryGroupPath(node.path)}
          >
            <span className="skills-factory-group-copy">
              <span>{node.label}</span>
              {node.direct_skill_count > 0 ? (
                <span className="skills-factory-group-meta">{node.direct_skill_count} direct</span>
              ) : null}
            </span>
            <span className="tag">{node.total_skill_count}</span>
          </button>
          {node.path ? (
            <div className="plane-form-section-actions">
              <button
                className="ghost-button compact-button"
                type="button"
                onClick={() => applyFactoryGroupSelection(node.path, true)}
              >
                Select group
              </button>
              <button
                className="ghost-button compact-button"
                type="button"
                onClick={() => applyFactoryGroupSelection(node.path, false)}
              >
                Clear group
              </button>
            </div>
          ) : null}
        </div>
        {hasChildren && isExpanded ? (
          <div className="skills-factory-group-children">
            {node.children.map((child) => renderFactoryGroupNode(child))}
          </div>
        ) : null}
      </div>
    );
  }

  return (
    <div className="plane-form-builder">
      <NodeNameDatalist id={nodeOptionsListId} hostdHosts={hostdHosts} />
      <div className="plane-form-toggle">
        <div className="plane-form-section-header">
          <InfoLabel info="Fill the form for the UI-only DemoExchange DemoApp deployment flow. The preset uses the selected Model Library artifact node and the connected local node by default. Network layouts remain editable in the placement section.">
            DemoExchange preset
          </InfoLabel>
          <p className="plane-form-section-copy">
            Uses Model Library Qwen3.6-35B-A3B Q8 when present, storage node {defaultStorageNode}, execution node {defaultExecutionNode}, app on 127.0.0.1:18110, public base path /.
          </p>
        </div>
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.sourceStorageNode}>Storage node</InfoLabel>
            <input
              className={inputClassName(
                Boolean(fieldError("Source storage node is required for worker model preparation")),
              )}
              list={nodeOptionsListId}
              value={form.materializationSourceNodeName}
              onChange={bindText("materializationSourceNodeName")}
              placeholder={defaultStorageNode}
            />
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.executionNode}>Execution node</InfoLabel>
            <input
              className={inputClassName(Boolean(fieldError("Execution node is required.")))}
              list={nodeOptionsListId}
              value={form.executionNode}
              onChange={bindText("executionNode")}
              placeholder={defaultExecutionNode}
            />
          </label>
        </div>
        <SectionActions>
          <button className="ghost-button" type="button" onClick={applyLtCypherPreset}>
            Apply lt-cypher-ai preset
          </button>
          <button className="ghost-button" type="button" onClick={runLtCypherPreflight}>
            Run preset preflight
          </button>
          {onResetLtCypherDeployment ? (
            <button
              className="ghost-button danger-button"
              type="button"
              onClick={onResetLtCypherDeployment}
            >
              Reset failed lt-cypher-ai deployment
            </button>
          ) : null}
        </SectionActions>
        {ltCypherPreflight ? (
          <div className="model-library-picker preset-preflight">
            <div className="model-library-picker-head preset-preflight-head">
              <div>Check</div>
              <div>Status</div>
              <div>Detail</div>
            </div>
            <div className="model-library-picker-body">
              {ltCypherPreflight.map((item) => (
                <div
                  className={`model-library-picker-row preset-preflight-row${item.passed ? " is-selected" : ""}`}
                  key={item.key}
                >
                  <strong>{item.label}</strong>
                  <span className={`tag ${item.passed ? "is-ok" : "is-critical"}`}>
                    {item.passed ? "pass" : "fail"}
                  </span>
                  <span>{item.detail}</span>
                </div>
              ))}
            </div>
          </div>
        ) : null}
      </div>

      <SectionHeader
        title="Plane"
        description="Identity and mode for the plane you are about to create."
      />
      <div className="plane-form-grid">
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.planeName}>Plane name</InfoLabel>
          <input
            className={inputClassName(Boolean(fieldError("Plane name is required")))}
            value={form.planeName}
            onChange={bindText("planeName")}
          />
          <FieldHint message={fieldError("Plane name is required")} />
        </label>
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.planeMode}>Plane mode</InfoLabel>
          <select className="text-input" value={form.planeMode} onChange={bindPlaneMode()}>
            <option value="llm">llm</option>
            <option value="compute">compute</option>
          </select>
        </label>
      </div>

      <SectionHeader
        title="Features"
        description="Plane-wide capabilities and protection flags."
      />
      <div className="plane-features-grid">
        <FeatureToggle
          title="Skills"
          info={FIELD_INFO.skillsEnabled}
          active={form.planeMode === "llm" && form.skillsEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("skillsEnabled")}
        />
        <FeatureToggle
          title="Isolated Browsing"
          info={FIELD_INFO.browsingEnabled}
          active={form.planeMode === "llm" && form.browsingEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("browsingEnabled")}
        />
        <FeatureToggle
          title="Knowledge Base"
          info={FIELD_INFO.knowledgeEnabled}
          active={form.planeMode === "llm" && form.knowledgeEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("knowledgeEnabled")}
        />
        <FeatureToggle
          title="Context Compression"
          info={FIELD_INFO.contextCompressionEnabled}
          active={form.planeMode === "llm" && form.contextCompressionEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("contextCompressionEnabled")}
        />
        <FeatureToggle
          title="Tool Disclosure"
          info={FIELD_INFO.toolDisclosureEnabled}
          active={form.planeMode === "llm" && form.toolDisclosureEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("toolDisclosureEnabled")}
        />
        <FeatureToggle
          title="TurboQuant"
          info={FIELD_INFO.turboquantEnabled}
          active={form.planeMode === "llm" && form.turboquantEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("turboquantEnabled")}
        />
        <FeatureToggle
          title="Voice Listener"
          info={FIELD_INFO.voiceListenerEnabled}
          active={form.planeMode === "llm" && form.voiceListenerEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("voiceListenerEnabled")}
        />
        <FeatureToggle
          title="Voice Maker"
          info={FIELD_INFO.voiceMakerEnabled}
          active={form.planeMode === "llm" && form.voiceMakerEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("voiceMakerEnabled")}
        />
        <FeatureToggle
          title="Maglev Service"
          info={FIELD_INFO.maglevServiceEnabled}
          active={form.planeMode === "llm" && form.maglevServiceEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("maglevServiceEnabled")}
        />
        <FeatureToggle
          title="App"
          info={FIELD_INFO.appEnabled}
          active={form.appEnabled}
          onToggle={toggleFeature("appEnabled")}
        />
        <FeatureToggle
          title="Secured Connection"
          info={FIELD_INFO.securedConnectionEnabled}
          active={form.securedConnectionEnabled}
          onToggle={toggleFeature("securedConnectionEnabled")}
        />
        <FeatureToggle
          title="Protected Plane"
          info={FIELD_INFO.protectedPlane}
          active={form.protectedPlane || form.securedConnectionEnabled}
          disabled={form.securedConnectionEnabled}
          disabledLabel="Secured"
          onToggle={toggleFeature("protectedPlane")}
        />
      </div>
      <KnowledgeBaseSelectorModal
        open={knowledgeSelectorOpen}
        selectedKnowledgeIds={form.selectedKnowledgeIds}
        onClose={() => setKnowledgeSelectorOpen(false)}
        onToggleKnowledge={toggleKnowledgeSelection}
        onSelectAll={selectKnowledgeIds}
        onUnselectAll={unselectKnowledgeIds}
      />

      {form.securedConnectionEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.securedConnectionEnabled}>Secured Connection</InfoLabel>
            <p className="plane-form-section-copy">
              HTTPS/TLS is required and only selected User Storage identities can obtain SSH API sessions.
            </p>
          </div>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.securedConnectionUserIds}>Filter users</InfoLabel>
            <input
              className="text-input"
              value={securedUserFilter}
              onChange={(event) => setSecuredUserFilter(event.target.value)}
              placeholder="Search by name, key, fingerprint, or authorization date"
            />
          </label>
          <div className="factory-skill-table-shell">
            <table className="factory-skill-table">
              <thead>
                <tr>
                  <th>Select</th>
                  <th>Name</th>
                  <th>Fingerprint</th>
                  <th>Last auth</th>
                  <th>Id</th>
                </tr>
              </thead>
              <tbody>
                {filteredSecuredUsers.length === 0 ? (
                  <tr>
                    <td colSpan="5" className="factory-skill-table-empty">
                      No User Storage records match the current filter.
                    </td>
                  </tr>
                ) : (
                  filteredSecuredUsers.map((item) => {
                    const selected = Array.isArray(form.securedConnectionUserIds)
                      ? form.securedConnectionUserIds.includes(item.id)
                      : false;
                    return (
                      <tr key={item.id}>
                        <td>
                          <input
                            type="checkbox"
                            checked={selected}
                            onChange={() => toggleSecuredConnectionUser(item.id)}
                          />
                        </td>
                        <td>{item.name || "unnamed-user"}</td>
                        <td className="factory-skill-table-id">{item.fingerprint || "none"}</td>
                        <td>{item.last_authorized_at || "never"}</td>
                        <td className="factory-skill-table-id">{item.id}</td>
                      </tr>
                    );
                  })
                )}
              </tbody>
            </table>
          </div>
          <FieldHint message={fieldError("Secured Connection requires at least one selected User Storage user.")} />
        </div>
      ) : null}

      {form.planeMode === "llm" && form.knowledgeEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.knowledgeEnabled}>Knowledge Base</InfoLabel>
            <p className="plane-form-section-copy">
              Selected canonical knowledge records are attached by latest knowledge id.
            </p>
          </div>
          <SectionActions>
            <button
              className="ghost-button"
              type="button"
              onClick={() => setKnowledgeSelectorOpen(true)}
            >
              Select knowledge
            </button>
          </SectionActions>
          <SectionMeta>
            {(Array.isArray(form.selectedKnowledgeIds) ? form.selectedKnowledgeIds.length : 0)} selected
          </SectionMeta>
        </div>
      ) : null}

      {form.planeMode === "llm" && form.browsingEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.browsingEnabled}>Isolated Browsing</InfoLabel>
            <p className="plane-form-section-copy">
              Search and sanitized fetch are enabled. Browser sessions stay approval-gated until
              explicitly allowed below.
            </p>
          </div>
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              checked={form.browserSessionEnabled}
              onChange={bindCheck("browserSessionEnabled")}
            />
            <InfoLabel info={FIELD_INFO.browserSessionEnabled} className="field-label-inline">
              Enable browser sessions
            </InfoLabel>
          </label>
          <FieldHint
            message={fieldWarning("Browser sessions are ignored until Isolated Browsing is enabled.")}
            severity="warning"
          />
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.renderedBrowserEnabled}
                onChange={bindCheck("renderedBrowserEnabled")}
              />
              <InfoLabel info={FIELD_INFO.renderedBrowserEnabled} className="field-label-inline">
                Enable rendered browser
              </InfoLabel>
            </label>
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.browsingLoginEnabled}
                onChange={bindCheck("browsingLoginEnabled")}
              />
              <InfoLabel info={FIELD_INFO.browsingLoginEnabled} className="field-label-inline">
                Enable login sessions
              </InfoLabel>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingMaxSearchResults}>Max search results</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.browsingMaxSearchResults}
                onChange={bindNumber("browsingMaxSearchResults")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingMaxFetchBytes}>Max fetch bytes</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.browsingMaxFetchBytes}
                onChange={bindNumber("browsingMaxFetchBytes")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingMaxBrowserSessions}>Max browser sessions</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                max="256"
                value={form.browsingMaxBrowserSessions}
                onChange={bindNumber("browsingMaxBrowserSessions")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.browsingSessionIdleTimeoutSeconds}>Session idle timeout, seconds</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="30"
                max="86400"
                value={form.browsingSessionIdleTimeoutSeconds}
                onChange={bindNumber("browsingSessionIdleTimeoutSeconds")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.webgatewayImage}>WebGateway image</InfoLabel>
              <input
                className="text-input"
                value={form.webgatewayImage}
                onChange={bindText("webgatewayImage")}
              />
            </label>
          </div>
        </div>
      ) : null}

      {form.planeMode === "llm" && form.turboquantEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.turboquantEnabled}>TurboQuant</InfoLabel>
            <p className="plane-form-section-copy">
              KV-cache quantization for the llama.cpp serving path. Implicit defaults when enabled:
              {` ${TURBOQUANT_DEFAULT_CACHE_TYPE_K} / ${TURBOQUANT_DEFAULT_CACHE_TYPE_V}`}.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.turboquantCacheTypeK}>K cache type</InfoLabel>
              <select
                className="text-input"
                value={form.turboquantCacheTypeK}
                onChange={bindText("turboquantCacheTypeK")}
              >
                {TURBOQUANT_CACHE_TYPES.map((item) => (
                  <option key={item} value={item}>
                    {item}
                  </option>
                ))}
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.turboquantCacheTypeV}>V cache type</InfoLabel>
              <select
                className="text-input"
                value={form.turboquantCacheTypeV}
                onChange={bindText("turboquantCacheTypeV")}
              >
                {TURBOQUANT_CACHE_TYPES.map((item) => (
                  <option key={item} value={item}>
                    {item}
                  </option>
                ))}
              </select>
            </label>
          </div>
        </div>
      ) : null}

      {form.planeMode === "llm" && form.contextCompressionEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.contextCompressionEnabled}>
              Context Compression
            </InfoLabel>
            <p className="plane-form-section-copy">
              Controller-side prompt compaction for dialog history and Knowledge Base context
              before the request reaches infer.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.contextCompressionMode}>Mode</InfoLabel>
              <input
                className="text-input"
                value={form.contextCompressionMode}
                onChange={bindText("contextCompressionMode")}
                readOnly
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.contextCompressionTarget}>Target</InfoLabel>
              <input
                className="text-input"
                value={form.contextCompressionTarget}
                onChange={bindText("contextCompressionTarget")}
                readOnly
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.contextCompressionMemoryPriority}>
                Memory priority
              </InfoLabel>
              <input
                className="text-input"
                value={form.contextCompressionMemoryPriority}
                onChange={bindText("contextCompressionMemoryPriority")}
                readOnly
              />
            </label>
          </div>
        </div>
      ) : null}

      {form.planeMode === "llm" && form.toolDisclosureEnabled ? (
        <div className="plane-form-toggle">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.toolDisclosureMinimumSchemaBytes}>
              Tool schema threshold (bytes)
            </InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1024"
              max="1048576"
              value={form.toolDisclosureMinimumSchemaBytes}
              onChange={bindText("toolDisclosureMinimumSchemaBytes")}
            />
          </label>
        </div>
      ) : null}

      {form.planeMode === "llm" && form.voiceListenerEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.voiceListenerEnabled}>Voice Listener</InfoLabel>
            <p className="plane-form-section-copy">
              Plane-owned whisper.cpp ASR listener and wake phrase configuration.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerWakePhrase}>Wake phrase</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Voice Listener Wake Phrase is required.")))}
                value={form.voiceListenerWakePhrase}
                onChange={bindText("voiceListenerWakePhrase")}
              />
              <FieldHint message={fieldError("Voice Listener Wake Phrase is required.")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerLanguage}>Language</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerLanguage}
                onChange={bindText("voiceListenerLanguage")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerModel}>Whisper model path</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Voice Listener requires a Whisper model.")))}
                value={form.voiceListenerModelPath}
                onChange={bindText("voiceListenerModelPath")}
              />
              <FieldHint message={fieldError("Voice Listener requires a Whisper model.")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.sourceStorageNode}>Whisper model node</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerModelNodeName}
                onChange={bindText("voiceListenerModelNodeName")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerModel}>Container mount path</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerModelMountPath}
                onChange={bindText("voiceListenerModelMountPath")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerModel}>Voice image</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerImage}
                onChange={bindText("voiceListenerImage")}
              />
            </label>
          </div>
          <div className="field-label">
            <InfoLabel
              info="Choose one whisper.cpp artifact from Model Library. The selected row becomes the Voice Listener model source."
              className="field-label-title"
            >
              Whisper Model Library
            </InfoLabel>
            <ModelLibraryPicker
              items={whisperModelLibraryItems}
              selectedPath={form.voiceListenerModelPath}
              onSelect={selectVoiceListenerModel}
            />
          </div>
        </div>
      ) : null}

      {form.planeMode === "llm" && form.voiceMakerEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Voice Maker</InfoLabel>
            <p className="plane-form-section-copy">
              Plane-owned streaming text-to-speech service with a stable named voice profile.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.voiceMakerPrewarm !== false}
                onChange={bindCheck("voiceMakerPrewarm")}
              />
              <InfoLabel info={FIELD_INFO.voiceMakerPrewarm} className="field-label-inline">
                Prewarm at plane start
              </InfoLabel>
            </label>
            <label className="field-label">
              <InfoLabel info="Short runs one startup probe. Representative also warms medium, long, and concurrent PCM paths before readiness.">
                Prewarm profile
              </InfoLabel>
              <select
                className="text-input"
                value={form.voiceMakerPrewarmProfile}
                onChange={bindText("voiceMakerPrewarmProfile")}
              >
                <option value="representative">Representative</option>
                <option value="short">Short</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Engine</InfoLabel>
              <select
                className="text-input"
                value={form.voiceMakerEngine}
                onChange={bindText("voiceMakerEngine")}
              >
                <option value="qwen3-tts-vllm-omni">Qwen3-TTS with vLLM-Omni</option>
                <option value="omnivoice">OmniVoice (legacy)</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerLanguage}>Default language</InfoLabel>
              <select
                className="text-input"
                value={form.voiceMakerLanguage}
                onChange={bindText("voiceMakerLanguage")}
              >
                <option value="ru">Russian</option>
                <option value="en">English</option>
                <option value="de">German</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Voice profile</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerProfile}
                onChange={bindText("voiceMakerProfile")}
                placeholder={VOICE_MAKER_DEFAULT_PROFILE}
              />
            </label>
            {form.voiceMakerEngine !== "omnivoice" ? <>
              <label className="field-label">
                <InfoLabel info="Number of codec frames in each steady PCM block. Smaller values reduce delivery gaps but add decoder work.">
                  Codec chunk frames
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="100"
                  value={form.voiceMakerCodecChunkFrames}
                  onChange={bindNumber("voiceMakerCodecChunkFrames")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Number of frames in the first PCM block. Keep this small for low first-audio latency.">
                  Initial codec frames
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="100"
                  value={form.voiceMakerInitialCodecChunkFrames}
                  onChange={bindNumber("voiceMakerInitialCodecChunkFrames")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Comma-separated sizes for the first PCM blocks. Each value must not exceed the steady block size.">
                  Codec chunk ramp
                </InfoLabel>
                <input className="text-input"
                  value={form.voiceMakerCodecChunkRamp}
                  onChange={bindText("voiceMakerCodecChunkRamp")}
                  placeholder="1, 2, 4, 8" />
              </label>
              <label className="field-label">
                <InfoLabel info="Decoder context retained between PCM blocks. This must match the model decoder window.">
                  Codec context frames
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="4096"
                  value={form.voiceMakerCodecLeftContextFrames}
                  onChange={bindNumber("voiceMakerCodecLeftContextFrames")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Maximum number of active output streams kept in the low-latency window.">
                  Active stream window
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="16"
                  value={form.voiceMakerActiveStreamWindow}
                  onChange={bindNumber("voiceMakerActiveStreamWindow")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Maximum concurrent sequences allocated in each Qwen3-TTS stage.">
                  Voice sequences
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="128"
                  value={form.voiceMakerMaxNumSeqs}
                  onChange={bindNumber("voiceMakerMaxNumSeqs")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Exact Stage 0 KV-cache limit in MiB. Use zero to let vLLM calculate the value.">
                  Talker KV cache, MiB
                </InfoLabel>
                <input className="text-input" type="number" min="0" max="65536"
                  value={form.voiceMakerStage0KvCacheMemoryMb}
                  onChange={bindNumber("voiceMakerStage0KvCacheMemoryMb")} />
              </label>
            </> : null}
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerModel}>TTS model path</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Voice Maker requires a TTS model.")))}
                value={form.voiceMakerModelPath}
                onChange={bindText("voiceMakerModelPath")}
              />
              <FieldHint message={fieldError("Voice Maker requires a TTS model.")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.sourceStorageNode}>TTS model node</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerModelNodeName}
                onChange={bindText("voiceMakerModelNodeName")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerModel}>Container mount path</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerModelMountPath}
                onChange={bindText("voiceMakerModelMountPath")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerModel}>Voice image</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerImage}
                onChange={bindText("voiceMakerImage")}
              />
            </label>
            {form.voiceMakerEngine === "omnivoice" ? <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Legacy voice instruction</InfoLabel>
              <textarea
                className="editor-textarea plane-form-textarea"
                value={form.voiceMakerInstruct}
                onChange={bindText("voiceMakerInstruct")}
                rows={3}
              />
            </label> : null}
          </div>
          <div className="field-label">
            <InfoLabel
              info="Choose a Qwen3-TTS Base or legacy OmniVoice source bundle from Model Library."
              className="field-label-title"
            >
              TTS Model Library
            </InfoLabel>
            <ModelLibraryPicker
              items={omniVoiceModelLibraryItems}
              selectedPath={form.voiceMakerModelPath}
              onSelect={selectVoiceMakerModel}
            />
          </div>
        </div>
      ) : null}

      <SectionHeader
        title="Runtime"
        description={
          form.planeMode === "compute"
            ? "Custom worker runtime plane with explicit worker container startup."
            : "Choose the infer runtime and GPU placement layout used by this LLM plane."
        }
      />
      <div className="plane-form-grid">
        {form.planeMode === "llm" ? (
          <>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.runtimeEngine}>Runtime engine</InfoLabel>
              <select
                className="text-input"
                value={form.runtimeEngine}
                onChange={(event) =>
                  updatePlaneDialogForm(setDialog, (current) => ({
                    ...current,
                    runtimeEngine: event.target.value,
                    distributedBackend: event.target.value === "vllm" ? "mp" : "llama_rpc",
                    inferReplicas: event.target.value === "vllm" ? 1 : current.inferReplicas,
                  }))
                }
              >
                <option value="llama.cpp">llama.cpp</option>
                <option value="vllm">vLLM</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.distributedBackend}>Backend</InfoLabel>
              <select
                className="text-input"
                value={form.runtimeEngine === "vllm" ? form.distributedBackend : "llama_rpc"}
                onChange={bindText("distributedBackend")}
                disabled={form.runtimeEngine !== "vllm"}
              >
                {form.runtimeEngine === "vllm" ? (
                  <>
                    <option value="mp">mp</option>
                    <option value="ray">ray</option>
                    <option value="local">local</option>
                  </>
                ) : (
                  <option value="llama_rpc">llama_rpc</option>
                )}
              </select>
            </label>
          </>
        ) : null}
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.workers}>Workers</InfoLabel>
          <input
            className="text-input"
            type="number"
            min="1"
            value={form.workers}
            onChange={bindNumber("workers")}
          />
        </label>
        {form.planeMode === "compute" ? (
          <>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerImage}>Worker image</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Worker image is required for compute planes.")))}
                value={form.workerImage}
                onChange={bindText("workerImage")}
              />
              <FieldHint message={fieldError("Worker image is required for compute planes.")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerStartType}>Worker start type</InfoLabel>
              <select
                className="text-input"
                value={form.workerStartType}
                onChange={bindText("workerStartType")}
              >
                <option value="script">script</option>
                <option value="command">command</option>
              </select>
            </label>
          </>
        ) : null}
      </div>
      {form.planeMode === "compute" ? (
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.workerStartValue}>
              {form.workerStartType === "script" ? "Worker script ref" : "Worker command"}
            </InfoLabel>
            <input
              className={inputClassName(Boolean(fieldError("Worker start is required for compute planes.")))}
              value={form.workerStartValue}
              onChange={bindText("workerStartValue")}
            />
            <FieldHint message={fieldError("Worker start is required for compute planes.")} />
          </label>
        </div>
      ) : null}

      {form.planeMode === "llm" ? (
        <>
          <SectionHeader
            title="Model"
            description="Choose a local model or point the plane at a remote model source."
          />
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.modelSourceType}>Model source type</InfoLabel>
              <select
                className="text-input"
                value={form.modelSourceType}
                onChange={bindText("modelSourceType")}
              >
                <option value="library">library</option>
                <option value="local">local</option>
                <option value="huggingface">huggingface</option>
                <option value="catalog">catalog</option>
                <option value="url">url</option>
              </select>
            </label>
          </div>

          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.modelRef}>Model ref</InfoLabel>
              <input
                className={inputClassName(
                  Boolean(fieldError("Model ref is required for catalog or huggingface sources")),
                )}
                value={form.modelRef}
                onChange={bindText("modelRef")}
              />
              <FieldHint
                message={fieldError("Model ref is required for catalog or huggingface sources")}
              />
            </label>
          </div>

          {form.modelSourceType === "library" || form.modelSourceType === "local" ? (
            <div className="field-label">
              <InfoLabel
                info="Choose one locally available model from Model Library. The selected row becomes the plane model source."
                className="field-label-title"
              >
                Model Library
              </InfoLabel>
              <ModelLibraryPicker
                items={modelLibraryItems}
                selectedPath={form.modelPath}
                onSelect={selectLocalModel}
              />
              <FieldHint
                message={
                  fieldError("Local model path is required when model source type is local") ||
                  fieldError("Model Library selection is required when model source type is library")
                }
              />
            </div>
          ) : null}

          {form.modelSourceType === "url" ? (
            <div className="plane-form-grid plane-form-grid-wide">
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.modelUrl}>Primary model URL</InfoLabel>
                <input
                  className={inputClassName(
                    Boolean(fieldError("At least one model URL is required for url sources")),
                  )}
                  value={form.modelUrl}
                  onChange={bindText("modelUrl")}
                />
                <FieldHint
                  message={fieldError("At least one model URL is required for url sources")}
                />
              </label>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.modelUrls}>Additional model URLs</InfoLabel>
                <textarea
                  className="editor-textarea plane-form-textarea"
                  value={form.modelUrls}
                  onChange={bindText("modelUrls")}
                />
              </label>
            </div>
          ) : null}
        </>
      ) : null}

      {form.planeMode === "llm" && form.skillsEnabled ? (
        <AdvancedSection
          title="Skills sources"
          description="Attach canonical Skills Factory records only when this plane actually needs them."
        >
          <label className="field-label">
            <span className="field-label-title">Filter factory skills</span>
            <input
              className="text-input"
              value={factorySkillFilter}
              onChange={(event) => setFactorySkillFilter(event.target.value)}
              placeholder="Search by id, name, description, content, or plane usage"
            />
          </label>
          <div className="skills-factory-selector-layout">
            <div className="skills-factory-group-shell">
              <div className="plane-form-section-header">
                <span className="field-label-title">Groups</span>
              </div>
              <div className="toolbar">
                <button
                  className="ghost-button compact-button"
                  type="button"
                  disabled={!selectedFactoryGroupPath}
                  onClick={() => setSelectedFactoryGroupPath("")}
                >
                  Show all
                </button>
                <button
                  className="ghost-button compact-button"
                  type="button"
                  onClick={() => setExpandedFactoryGroupPaths(factoryTreePaths)}
                >
                  Expand all
                </button>
                <button
                  className="ghost-button compact-button"
                  type="button"
                  onClick={() => setExpandedFactoryGroupPaths([""])}
                >
                  Collapse tree
                </button>
              </div>
              <div className="skills-factory-group-tree">
                {renderFactoryGroupNode(factoryGroupTree)}
              </div>
            </div>
            <div className="factory-skill-table-shell">
              <table className="factory-skill-table">
                <thead>
                  <tr>
                    <th>Select</th>
                    <th>Group</th>
                    <th>Name</th>
                    <th>Id</th>
                    <th>Planes</th>
                    <th>Description</th>
                  </tr>
                </thead>
                <tbody>
                  {filteredFactorySkills.length === 0 ? (
                    <tr>
                      <td colSpan="6" className="factory-skill-table-empty">
                        No Skills Factory records match the current filter.
                      </td>
                    </tr>
                  ) : (
                    filteredFactorySkills.map((item) => {
                      const selected = Array.isArray(form.factorySkillIds)
                        ? form.factorySkillIds.includes(item.id)
                        : false;
                      return (
                        <tr key={item.id}>
                          <td>
                            <input
                              type="checkbox"
                              checked={selected}
                              onChange={() => toggleFactorySkill(item.id)}
                            />
                          </td>
                          <td>{formatSkillGroupPath(item.group_path)}</td>
                          <td>{item.name || "unnamed-skill"}</td>
                          <td className="factory-skill-table-id">{item.id}</td>
                          <td>
                            {Array.isArray(item.plane_names)
                              ? item.plane_names.length
                              : item.plane_count || 0}
                          </td>
                          <td>{item.description || "No description"}</td>
                        </tr>
                      );
                    })
                  )}
                </tbody>
              </table>
            </div>
          </div>
        </AdvancedSection>
      ) : null}

      {form.planeMode === "llm" ? (
        <AdvancedSection
          title="Interaction defaults"
          description="Override the plane identity exposed to clients and default assistant interaction behavior."
        >
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.servedModelName}>Served model name</InfoLabel>
              <input className="text-input" value={form.servedModelName} onChange={bindText("servedModelName")} />
              <FieldHint
                message={!form.servedModelNameManual ? `Derived from plane name: ${deriveServedModelName(form.planeName)}` : ""}
                severity="warning"
              />
            </label>
            <div className="plane-form-section-actions">
              <button
                className="ghost-button compact-button"
                type="button"
                disabled={!form.servedModelNameManual}
                onClick={() => resetDerivedField("servedModelName")}
              >
                Use derived value
              </button>
            </div>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.defaultResponseLanguage}>Default response language</InfoLabel>
              <select
                className="text-input"
                value={form.defaultResponseLanguage}
                onChange={bindText("defaultResponseLanguage")}
              >
                {languageOptions.map((option) => (
                  <option key={option.value} value={option.value}>
                    {option.value}
                  </option>
                ))}
              </select>
            </label>
          </div>
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.followUserLanguage}
                onChange={bindCheck("followUserLanguage")}
              />
              <InfoLabel info={FIELD_INFO.followUserLanguage} className="field-label-inline">
                Follow user language
              </InfoLabel>
            </label>
          </div>
          <div className="plane-form-grid">
            {RESPONSE_FEATURES.map((feature) => {
              const requirements = responseRequirements[feature.key];
              const invalid = Boolean(form[feature.key]) && requirements.length > 0;
              const hintId = `plane-${feature.name}-hint`;
              return (
                <div key={feature.key}>
                  <label className="field-label plane-checkbox">
                    <input
                      type="checkbox"
                      name={feature.name}
                      checked={form[feature.key] ?? feature.defaultValue}
                      onChange={bindCheck(feature.key)}
                      aria-describedby={hintId}
                      aria-invalid={invalid || undefined}
                    />
                    <span className="field-label-inline">{feature.label}</span>
                  </label>
                  <div id={hintId} className={invalid ? "field-hint is-error" : "plane-form-section-copy"}>
                    {FIELD_INFO[feature.key]}
                    {requirements.length > 0 ? ` To use this feature: ${requirements.join(" ")}` : ""}
                  </div>
                </div>
              );
            })}
          </div>
          <AdvancedSection
            title="Response protocol and diagnostics"
            description="Technical settings. Select the protocol explicitly; feature checkboxes do not change it."
          >
            <div className="plane-form-grid">
              <label className="field-label">
                Public response protocol
                <select
                  className="text-input"
                  name="response_protocol"
                  value={form.responseProtocol}
                  onChange={bindText("responseProtocol")}
                >
                  <option value="default">Default</option>
                  <option value="public-v1">Public response protocol (public-v1)</option>
                </select>
              </label>
              {form.responseProtocol === "public-v1" ? (
                <div>
                  <label className="field-label">
                    Response Skill (required)
                    <select
                      className="text-input"
                      name="response_skill_id"
                      value={form.responseSkillId}
                      onChange={bindText("responseSkillId")}
                      required
                      aria-describedby="plane-response-skill-hint"
                      aria-invalid={responseRequirements.actionExplanationsEnabled.includes(RESPONSE_SKILL_REQUIREMENT) || undefined}
                    >
                      <option value="">Select a response Skill</option>
                      {(form.factorySkillIds || []).map((id) => (
                        <option key={id} value={id}>{skillsFactoryItems.find((item) => item.id === id)?.name || id}</option>
                      ))}
                    </select>
                  </label>
                  <div id="plane-response-skill-hint" className="plane-form-section-copy">
                    Enable Skills and select a canonical response Skill attached to this plane in Skills Factory.
                  </div>
                </div>
              ) : null}
              <div>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    name="intermediate_output_enabled"
                    checked={form.intermediateOutputEnabled}
                    onChange={bindCheck("intermediateOutputEnabled")}
                    aria-describedby="plane-intermediate-output-hint"
                  />
                  <span className="field-label-inline">Diagnostic intermediate output</span>
                </label>
                <div id="plane-intermediate-output-hint" className="plane-form-section-copy">
                  {FIELD_INFO.intermediateOutputEnabled}
                </div>
              </div>
            </div>
          </AdvancedSection>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.systemPrompt}>System prompt</InfoLabel>
            <textarea
              className="editor-textarea plane-form-textarea"
              value={form.systemPrompt}
              onChange={bindText("systemPrompt")}
            />
          </label>
        </AdvancedSection>
      ) : null}

      <AdvancedSection
        title="Runtime tuning"
        description="Override performance and model materialization settings when the defaults are not enough."
      >
        {form.planeMode === "llm" ? (
          <>
            <div className="plane-form-grid">
              {form.runtimeEngine === "llama.cpp" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferReplicas}>Infer replicas</InfoLabel>
                  <input
                    className={inputClassName(
                      Boolean(
                        fieldError("Infer replicas must be a positive integer") ||
                          fieldError("Workers must be divisible by infer replicas"),
                      ),
                    )}
                    type="number"
                    min="1"
                    value={form.inferReplicas}
                    onChange={bindNumber("inferReplicas")}
                  />
                  <FieldHint message={fieldError("Infer replicas must be a positive integer")} />
                  <FieldHint message={fieldError("Workers must be divisible by infer replicas")} />
                </label>
              ) : null}
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.maxModelLen}>Max model len</InfoLabel>
                <input
                  className="text-input"
                  type="number"
                  min="1"
                  value={form.maxModelLen}
                  onChange={bindNumber("maxModelLen")}
                />
              </label>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.maxNumSeqs}>Max num seqs</InfoLabel>
                <input
                  className="text-input"
                  type="number"
                  min="1"
                  value={form.maxNumSeqs}
                  onChange={bindNumber("maxNumSeqs")}
                />
              </label>
              {form.runtimeEngine === "vllm" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.maxNumBatchedTokens}>
                    Max batched tokens
                  </InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="0"
                    value={form.maxNumBatchedTokens}
                    onChange={bindNumber("maxNumBatchedTokens")}
                  />
                </label>
              ) : null}
            </div>
            {form.runtimeEngine === "vllm" ? (
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.tensorParallelSize}>Tensor parallel size</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("Tensor parallel size must be a positive integer")))}
                    type="number"
                    min="1"
                    value={form.tensorParallelSize}
                    onChange={bindNumber("tensorParallelSize")}
                  />
                  <FieldHint message={fieldError("Tensor parallel size must be a positive integer")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.pipelineParallelSize}>Pipeline parallel size</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("Pipeline parallel size must be a positive integer")))}
                    type="number"
                    min="1"
                    value={form.pipelineParallelSize}
                    onChange={bindNumber("pipelineParallelSize")}
                  />
                  <FieldHint message={fieldError("Pipeline parallel size must be a positive integer")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmDtype}>vLLM dtype</InfoLabel>
                  <select className="text-input" value={form.vllmDtype} onChange={bindText("vllmDtype")}>
                    <option value="auto">auto</option>
                    <option value="float16">float16</option>
                    <option value="bfloat16">bfloat16</option>
                    <option value="float32">float32</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmKvCacheDtype}>vLLM KV cache dtype</InfoLabel>
                  <select
                    className="text-input"
                    value={form.vllmKvCacheDtype}
                    onChange={bindText("vllmKvCacheDtype")}
                  >
                    {VLLM_KV_CACHE_DTYPES.map((value) => (
                      <option key={value} value={value}>{value}</option>
                    ))}
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmQuantization}>vLLM quantization</InfoLabel>
                  <input
                    className="text-input"
                    value={form.vllmQuantization}
                    onChange={bindText("vllmQuantization")}
                    placeholder="awq, gptq, bitsandbytes, ..."
                  />
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmTrustRemoteCode}
                    onChange={bindCheck("vllmTrustRemoteCode")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmTrustRemoteCode} className="field-label-inline">
                    Trust remote code
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmReasoningParser}>Reasoning parser</InfoLabel>
                  <input
                    className="text-input"
                    value={form.vllmReasoningParser}
                    onChange={bindText("vllmReasoningParser")}
                    placeholder="deepseek_r1, ..."
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmToolCallParser}>Tool-call parser</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("vLLM auto tool choice requires a tool-call parser")))}
                    value={form.vllmToolCallParser}
                    onChange={bindText("vllmToolCallParser")}
                    placeholder="qwen3_coder, hermes, ..."
                  />
                  <FieldHint message={fieldError("vLLM auto tool choice requires a tool-call parser")} />
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmEnableAutoToolChoice}
                    onChange={bindCheck("vllmEnableAutoToolChoice")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmEnableAutoToolChoice} className="field-label-inline">
                    Auto tool choice
                  </InfoLabel>
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmLanguageModelOnly}
                    onChange={bindCheck("vllmLanguageModelOnly")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmLanguageModelOnly} className="field-label-inline">
                    Language-model-only
                  </InfoLabel>
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmPrefixCachingEnabled}
                    onChange={bindCheck("vllmPrefixCachingEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmPrefixCachingEnabled} className="field-label-inline">
                    Prefix caching
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmPrefixMatchUnit}>Prefix match unit</InfoLabel>
                  <input
                    className={inputClassName(Boolean(prefixMatchUnitError))}
                    type="number"
                    min="0"
                    max="65536"
                    step="1"
                    value={form.vllmPrefixMatchUnit}
                    onChange={bindNumber("vllmPrefixMatchUnit")}
                    disabled={!form.vllmPrefixCachingEnabled}
                    aria-invalid={Boolean(prefixMatchUnitError)}
                    aria-describedby={
                      prefixMatchUnitError ? "vllm-prefix-match-unit-error" : undefined
                    }
                  />
                  <FieldHint
                    id="vllm-prefix-match-unit-error"
                    message={prefixMatchUnitError}
                  />
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmMtpEnabled}
                    onChange={bindCheck("vllmMtpEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmMtpEnabled} className="field-label-inline">
                    MTP speculative decoding
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmMtpTokens}>MTP draft tokens</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("vLLM MTP token count must be at least 1")))}
                    type="number"
                    min="1"
                    step="1"
                    value={form.vllmMtpTokens}
                    onChange={bindText("vllmMtpTokens")}
                    disabled={!form.vllmMtpEnabled}
                  />
                  <FieldHint message={fieldError("vLLM MTP token count must be at least 1")} />
                </label>
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.vllmTunedConfigEnabled}
                    onChange={bindCheck("vllmTunedConfigEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.vllmTunedConfigEnabled} className="field-label-inline">
                    MoE tuned config
                  </InfoLabel>
                </label>
                <label className="field-label plane-form-wide">
                  <InfoLabel info={FIELD_INFO.vllmTunedConfigFolder}>MoE tuned config folder</InfoLabel>
                  <div className="inline-field-actions">
                    <input
                      className={inputClassName(Boolean(fieldError("vLLM MoE tuned config folder is required")))}
                      value={form.vllmTunedConfigFolder}
                      onChange={bindText("vllmTunedConfigFolder")}
                      disabled={!form.vllmTunedConfigEnabled}
                      placeholder={deriveVllmTunedConfigFolder(form.planeName)}
                    />
                    <button
                      type="button"
                      className="ghost-button compact-button"
                      disabled={!form.vllmTunedConfigEnabled}
                      onClick={() =>
                        updatePlaneDialogForm(setDialog, (current) => ({
                          ...current,
                          vllmTunedConfigFolder: deriveVllmTunedConfigFolder(current.planeName),
                        }))
                      }
                    >
                      Use plane path
                    </button>
                  </div>
                  <div className="field-hint">
                    Create or refresh this folder with naim-inferctl tune-vllm-moe-config on the target vLLM node.
                  </div>
                  <FieldHint message={fieldError("vLLM MoE tuned config folder is required")} />
                  <FieldHint message={fieldWarning("vLLM FP8 MoE planes should use a tuned config folder")} severity="warning" />
                </label>
              </div>
            ) : null}
            <div className="plane-form-grid">
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.gpuMemoryUtilization}>GPU memory utilization</InfoLabel>
                <input
                  className="text-input"
                  type="number"
                  step="0.05"
                  min="0.05"
                  max="1"
                  value={form.gpuMemoryUtilization}
                  onChange={bindNumber("gpuMemoryUtilization")}
                />
              </label>
              {form.runtimeEngine === "vllm" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.vllmKvCacheMemoryBytes}>KV cache memory bytes</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="0"
                    step="1073741824"
                    value={form.vllmKvCacheMemoryBytes}
                    onChange={bindNumber("vllmKvCacheMemoryBytes")}
                  />
                </label>
              ) : null}
            </div>
            {form.modelSourceType !== "local" ? (
              <>
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.materializationMode}>Materialization mode</InfoLabel>
                  <select
                    className="text-input"
                    value={form.materializationMode}
                    onChange={bindText("materializationMode")}
                  >
                    <option value="prepare_on_worker">prepare_on_worker</option>
                    <option value="download">download</option>
                    <option value="reference">reference</option>
                    <option value="copy">copy</option>
                  </select>
                </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.materializationLocalPath}>Materialization local path</InfoLabel>
                    <input
                      className="text-input"
                      value={form.materializationLocalPath}
                      onChange={bindText("materializationLocalPath")}
                    />
                  </label>
                </div>
                {form.materializationMode === "prepare_on_worker" ? (
                  <>
                    <div className="plane-form-grid">
                      <label className="field-label">
                        <InfoLabel info={FIELD_INFO.sourceStorageNode}>Source storage node</InfoLabel>
                        <input
                          className={inputClassName(
                            Boolean(fieldError("Source storage node is required for worker model preparation")),
                          )}
                          list={nodeOptionsListId}
                          value={form.materializationSourceNodeName}
                          onChange={bindText("materializationSourceNodeName")}
                        />
                        <FieldHint message={fieldError("Source storage node is required for worker model preparation")} />
                      </label>
                      <label className="field-label">
                        <InfoLabel info={FIELD_INFO.modelQuantization}>Quantization</InfoLabel>
                        <select
                          className="text-input"
                          value={form.modelQuantization}
                          onChange={bindText("modelQuantization")}
                        >
                          {MODEL_LIBRARY_QUANTIZATION_FILTERS.map((quantization) => (
                            <option key={quantization} value={quantization}>
                              {quantization}
                            </option>
                          ))}
                        </select>
                      </label>
                    </div>
                    <div className="plane-form-grid">
                      <label className="field-label">
                        <span className="field-label-title">Source format</span>
                        <input
                          className="text-input"
                          value={form.materializationSourceFormat}
                          onChange={bindText("materializationSourceFormat")}
                          placeholder="gguf, model-directory, safetensors"
                        />
                      </label>
                      <label className="field-label">
                        <span className="field-label-title">Source quantization</span>
                        <input
                          className="text-input"
                          value={form.materializationSourceQuantization}
                          onChange={bindText("materializationSourceQuantization")}
                          placeholder="Q8_0, Q4_K_M, base"
                        />
                      </label>
                      <label className="field-label">
                        <span className="field-label-title">Output format</span>
                        <input
                          className="text-input"
                          value={form.materializationDesiredOutputFormat}
                          onChange={bindText("materializationDesiredOutputFormat")}
                        />
                      </label>
                    </div>
                    <label className="field-label">
                      <span className="field-label-title">Source paths</span>
                      <textarea
                        className="editor-textarea plane-form-textarea"
                        value={(form.materializationSourcePaths || []).join("\n")}
                        onChange={(event) =>
                          updatePlaneDialogForm(setDialog, (current) => ({
                            ...current,
                            materializationSourcePaths: event.target.value
                              .split(/\r?\n/)
                              .map((item) => item.trim())
                              .filter(Boolean),
                          }))
                        }
                      />
                      <FieldHint message={fieldError("Source model paths are required for worker model preparation")} />
                    </label>
                    <div className="plane-form-grid">
                      <label className="field-label plane-checkbox">
                        <input
                          type="checkbox"
                          checked={form.modelWritebackEnabled}
                          onChange={bindCheck("modelWritebackEnabled")}
                        />
                        <span className="field-label-inline">Write prepared model back to storage</span>
                      </label>
                      <label className="field-label plane-checkbox">
                        <input
                          type="checkbox"
                          checked={form.modelWritebackIfMissing}
                          onChange={bindCheck("modelWritebackIfMissing")}
                        />
                        <span className="field-label-inline">Only upload if missing</span>
                      </label>
                    </div>
                    <label className="field-label">
                      <span className="field-label-title">Writeback target node</span>
                      <input
                        className="text-input"
                        list={nodeOptionsListId}
                        value={form.modelWritebackTargetNodeName}
                        onChange={bindText("modelWritebackTargetNodeName")}
                        placeholder="Defaults to source storage node"
                      />
                    </label>
                  </>
                ) : null}
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.targetFilename}>Target filename</InfoLabel>
                    <input
                      className="text-input"
                      value={form.modelTargetFilename}
                      onChange={bindText("modelTargetFilename")}
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.sha256}>SHA256</InfoLabel>
                    <input
                      className="text-input"
                      value={form.modelSha256}
                      onChange={bindText("modelSha256")}
                    />
                  </label>
                </div>
              </>
            ) : null}
          </>
        ) : (
          <div className="plane-form-section-copy">
            Compute planes use the explicit worker image and start command as the primary runtime contract.
          </div>
        )}
      </AdvancedSection>

      <AdvancedSection
        title="Networking"
        description="Override ports and the advertised server name only when defaults are unsuitable."
      >
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.gatewayPort}>Gateway port</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.gatewayPort}
              onChange={bindNumber("gatewayPort")}
            />
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.inferencePort}>Inference port</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.inferencePort}
              onChange={bindNumber("inferencePort")}
            />
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.serverName}>Server name</InfoLabel>
            <input className="text-input" value={form.serverName} onChange={bindText("serverName")} />
            <FieldHint
              message={!form.serverNameManual ? `Derived from plane name: ${deriveServerName(form.planeName)}` : ""}
              severity="warning"
            />
          </label>
        </div>
        <div className="plane-form-section-actions">
          <button
            className="ghost-button compact-button"
            type="button"
            disabled={!form.serverNameManual}
            onClick={() => resetDerivedField("serverName")}
          >
            Use derived server name
          </button>
        </div>
      </AdvancedSection>

      <AdvancedSection
        title="Placement and topology"
        description="Execution node selection is the normal path. Custom topology stays available only for legacy split-host and manual placement layouts."
      >
        <SectionMeta>{topologySummary}</SectionMeta>
        <SectionActions>
          <button className="ghost-button" type="button" onClick={enableSingleHostLayout}>
            Use selected-node layout
          </button>
          <button className="ghost-button" type="button" onClick={generateSplitHostLayout}>
            Generate legacy split-host layout
          </button>
        </SectionActions>
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.executionNode}>Execution node</InfoLabel>
            <input
              className={inputClassName(Boolean(fieldError("Execution node is required.")))}
              list={nodeOptionsListId}
              value={form.executionNode}
              onChange={bindText("executionNode")}
            />
            <FieldHint message={fieldError("Execution node is required.")} />
          </label>
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              checked={form.topologyEnabled}
              onChange={bindCheck("topologyEnabled")}
            />
            <InfoLabel info={FIELD_INFO.topologyEnabled} className="field-label-inline">
              Custom topology
            </InfoLabel>
          </label>
        </div>
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.topologyNodes}>Topology nodes</InfoLabel>
          <TopologyNodeRows
            nodes={form.topologyNodes}
            disabled={!form.topologyEnabled}
            onChange={updateTopologyNodes}
          />
          <FieldHint
            message={firstMatching(validation.errors, [
              "At least one topology node is required",
              "Each topology node row must have a node name",
              "Topology node names must be unique",
              "Referenced nodes are missing from topology",
            ])}
          />
        </label>
        <SectionMeta>{assignmentSummary}</SectionMeta>
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.placementMode}>Placement mode</InfoLabel>
            <select className="text-input" value={form.placementMode} onChange={bindText("placementMode")}>
              <option value="auto">auto</option>
              <option value="manual">manual</option>
              <option value="movable">movable</option>
            </select>
          </label>
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.shareMode}>Share mode</InfoLabel>
            <select className="text-input" value={form.shareMode} onChange={bindShareMode()}>
              <option value="exclusive">exclusive</option>
              <option value="shared">shared</option>
              <option value="best-effort">best-effort</option>
            </select>
            <FieldHint
              message={
                form.shareMode === "exclusive"
                  ? "Exclusive workers always reserve the whole GPU, so GPU fraction is fixed at 1.0."
                  : fieldError("Exclusive share mode requires GPU fraction equal to 1.0")
              }
              severity={form.shareMode === "exclusive" ? "warning" : "error"}
            />
          </label>
          {form.shareMode !== "exclusive" ? (
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.gpuFraction}>GPU fraction</InfoLabel>
              <input
                className={inputClassName(
                  Boolean(fieldError("Exclusive share mode requires GPU fraction equal to 1.0")),
                )}
                type="number"
                step="0.05"
                min="0"
                max="1"
                value={form.gpuFraction}
                onChange={bindNumber("gpuFraction")}
              />
            </label>
          ) : null}
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.workerGpuDevice}>Worker GPU device</InfoLabel>
            <input
              className="text-input"
              value={form.workerGpuDevice}
              onChange={bindText("workerGpuDevice")}
            />
          </label>
        </div>
        {form.topologyEnabled ? (
          <>
            <div className="plane-form-grid">
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.workerNode}>Worker node</InfoLabel>
                <input className="text-input" value={form.workerNode} onChange={bindText("workerNode")} />
              </label>
              {form.planeMode === "llm" ? (
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferNode}>Infer node</InfoLabel>
                  <input className="text-input" value={form.inferNode} onChange={bindText("inferNode")} />
                </label>
              ) : null}
            </div>
            <div className="plane-form-grid">
              <label className="field-label plane-checkbox">
                <input
                  type="checkbox"
                  checked={form.workerAssignmentsEnabled}
                  onChange={bindCheck("workerAssignmentsEnabled")}
                />
                <InfoLabel info={FIELD_INFO.workerAssignmentsEnabled} className="field-label-inline">
                  Per-worker assignments
                </InfoLabel>
              </label>
            </div>
            <SectionActions>
              <button className="ghost-button" type="button" onClick={matchAssignmentsToWorkers}>
                Match assignments to worker count
              </button>
            </SectionActions>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerAssignments}>Worker assignments</InfoLabel>
              <WorkerAssignmentRows
                assignments={form.workerAssignments}
                disabled={!form.workerAssignmentsEnabled}
                onChange={updateWorkerAssignments}
              />
              <FieldHint
                message={firstMatching(validation.errors, [
                  "Worker assignments count must match the number of workers",
                  "Each worker assignment must include a node name",
                ])}
              />
              <FieldHint
                message={fieldWarning("Per-worker assignments are easier to reason about")}
                severity="warning"
              />
            </label>
          </>
        ) : (
          <FieldHint
            message="Legacy per-service node pinning and per-worker assignments stay disabled until Custom topology is enabled."
            severity="warning"
          />
        )}
      </AdvancedSection>

      <AdvancedSection
        title="Worker overrides"
        description="Override worker container wiring only when the default worker runtime is not enough."
      >
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.memoryCapMb}>Worker memory cap MB</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.memoryCapMb}
              onChange={bindNumber("memoryCapMb")}
            />
          </label>
          {form.planeMode !== "compute" ? (
            <>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.workerImage}>Worker image</InfoLabel>
                <input className="text-input" value={form.workerImage} onChange={bindText("workerImage")} />
              </label>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.workerStartType}>Worker start type</InfoLabel>
                <select
                  className="text-input"
                  value={form.workerStartType}
                  onChange={bindText("workerStartType")}
                >
                  <option value="script">script</option>
                  <option value="command">command</option>
                </select>
              </label>
            </>
          ) : null}
        </div>
        {form.planeMode !== "compute" ? (
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerStartValue}>
                {form.workerStartType === "script" ? "Worker script ref" : "Worker command"}
              </InfoLabel>
              <input
                className="text-input"
                value={form.workerStartValue}
                onChange={bindText("workerStartValue")}
              />
            </label>
          </div>
        ) : null}
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.workerEnv}>Worker env</InfoLabel>
          <textarea
            className="editor-textarea plane-form-textarea"
            value={form.workerEnvText}
            onChange={bindText("workerEnvText")}
          />
        </label>
      </AdvancedSection>

      {form.planeMode === "llm" ? (
        <AdvancedSection
          title="Infer overrides"
          description="Leave this collapsed unless you need a custom infer container, node pinning, or explicit infer storage."
        >
          <div className="plane-form-toggle">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.inferOverridesEnabled}
                onChange={bindCheck("inferOverridesEnabled")}
              />
              <InfoLabel
                info="Enable this only if you want to override the default infer container wiring."
                className="field-label-inline"
              >
                Configure Infer Overrides
              </InfoLabel>
            </label>
            <div className="plane-form-toggle-copy">
              By default infer runs without a private disk. Enable infer storage only when the service truly needs writable local state.
            </div>
          </div>
          {form.inferOverridesEnabled ? (
            <>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferImage}>Infer image</InfoLabel>
                  <input className="text-input" value={form.inferImage} onChange={bindText("inferImage")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStartType}>Infer start type</InfoLabel>
                  <select
                    className="text-input"
                    value={form.inferStartType}
                    onChange={bindText("inferStartType")}
                  >
                    <option value="script">script</option>
                    <option value="command">command</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStartValue}>
                    {form.inferStartType === "script" ? "Infer script ref" : "Infer command"}
                  </InfoLabel>
                  <input
                    className="text-input"
                    value={form.inferStartValue}
                    onChange={bindText("inferStartValue")}
                  />
                </label>
              </div>
              <div className="plane-form-grid">
                {form.topologyEnabled ? (
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.inferNode}>Infer node</InfoLabel>
                    <input className="text-input" value={form.inferNode} onChange={bindText("inferNode")} />
                  </label>
                ) : (
                  <div className="field-label">
                    <InfoLabel info={FIELD_INFO.executionNode}>Infer node</InfoLabel>
                    <div className="plane-form-section-copy">
                      Infer colocates with the selected execution node unless legacy topology is enabled.
                    </div>
                  </div>
                )}
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={form.inferStorageEnabled}
                    onChange={bindCheck("inferStorageEnabled")}
                  />
                  <InfoLabel info={FIELD_INFO.inferStorageEnabled} className="field-label-inline">
                    Infer storage
                  </InfoLabel>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStorageSizeGb}>Infer storage GB</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="1"
                    value={form.inferStorageSizeGb}
                    onChange={bindNumber("inferStorageSizeGb")}
                    disabled={!form.inferStorageEnabled}
                  />
                </label>
              </div>
              <div className="plane-form-grid plane-form-grid-wide">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferStorageMountPath}>Infer storage mount path</InfoLabel>
                  <input
                    className="text-input"
                    value={form.inferStorageMountPath}
                    onChange={bindText("inferStorageMountPath")}
                    disabled={!form.inferStorageEnabled}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.inferEnv}>Infer env</InfoLabel>
                  <textarea
                    className="editor-textarea plane-form-textarea"
                    value={form.inferEnvText}
                    onChange={bindText("inferEnvText")}
                  />
                </label>
              </div>
            </>
          ) : null}
        </AdvancedSection>
      ) : null}

      <AdvancedSection
        title="Storage and resources"
        description="Control shared-disk size and opt into explicit writable storage only where it is justified."
      >
        <div className="plane-form-grid">
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.sharedDiskGb}>Shared disk GB</InfoLabel>
            <input
              className="text-input"
              type="number"
              min="1"
              value={form.sharedDiskGb}
              onChange={bindNumber("sharedDiskGb")}
            />
          </label>
          <label className="field-label plane-checkbox">
            <input
              type="checkbox"
              checked={form.workerStorageEnabled}
              onChange={bindCheck("workerStorageEnabled")}
            />
            <InfoLabel info={FIELD_INFO.workerStorageEnabled} className="field-label-inline">
              Worker storage
            </InfoLabel>
          </label>
        </div>
        {form.workerStorageEnabled ? (
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerStorageSizeGb}>Worker storage GB</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.workerStorageSizeGb}
                onChange={bindNumber("workerStorageSizeGb")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.workerStorageMountPath}>Worker storage mount path</InfoLabel>
              <input
                className="text-input"
                value={form.workerStorageMountPath}
                onChange={bindText("workerStorageMountPath")}
              />
            </label>
          </div>
        ) : null}
      </AdvancedSection>

      {form.appEnabled || (Array.isArray(form.extraApps) && form.extraApps.length > 0) ? (
        <AdvancedSection
          title="App advanced"
          description="Keep app storage and wiring explicit because app containers are treated as opaque user workloads."
        >
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appImage}>App image</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("App image is required when app is enabled")))}
                value={form.appImage}
                onChange={bindText("appImage")}
              />
              <FieldHint message={fieldError("App image is required when app is enabled")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appStartType}>App start type</InfoLabel>
              <select
                className="text-input"
                value={form.appStartType}
                onChange={bindText("appStartType")}
              >
                <option value="script">script</option>
                <option value="command">command</option>
              </select>
            </label>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appStartValue}>
                {form.appStartType === "script" ? "App script ref" : "App command"}
              </InfoLabel>
              <input
                className="text-input"
                value={form.appStartValue}
                onChange={bindText("appStartValue")}
              />
              <FieldHint
                message={fieldWarning("App start is empty. The app container will rely on its image default command.")}
                severity="warning"
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appHostPort}>App host port</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.appHostPort}
                onChange={bindNumber("appHostPort")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.appContainerPort}>App container port</InfoLabel>
              <input
                className="text-input"
                type="number"
                min="1"
                value={form.appContainerPort}
                onChange={bindNumber("appContainerPort")}
              />
            </label>
          </div>
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.appHostEnabled}
                onChange={bindCheck("appHostEnabled")}
              />
              <InfoLabel info={FIELD_INFO.appHostEnabled} className="field-label-inline">
                External app host
              </InfoLabel>
            </label>
            {form.topologyEnabled ? (
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.appNode}>App node</InfoLabel>
                <input className="text-input" value={form.appNode} onChange={bindText("appNode")} />
              </label>
            ) : (
              <div className="field-label">
                <InfoLabel info={FIELD_INFO.executionNode}>App placement</InfoLabel>
                <div className="plane-form-section-copy">
                  App runs on the selected execution node by default and moves only when External app host is enabled.
                </div>
              </div>
            )}
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.appVolumeEnabled}
                onChange={bindCheck("appVolumeEnabled")}
              />
              <InfoLabel info={FIELD_INFO.appVolumeEnabled} className="field-label-inline">
                App volume
              </InfoLabel>
            </label>
          </div>
          {form.appHostEnabled ? (
            <>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appHostAddress}>App host address</InfoLabel>
                  <input
                    className={inputClassName(Boolean(fieldError("External app host address is required.")))}
                    value={form.appHostAddress}
                    onChange={bindText("appHostAddress")}
                  />
                  <FieldHint message={fieldError("External app host address is required.")} />
                  <FieldHint message={fieldError("External app host requires the app container to be enabled.")} />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appHostAuthMode}>App host auth mode</InfoLabel>
                  <select
                    className="text-input"
                    value={form.appHostAuthMode}
                    onChange={bindText("appHostAuthMode")}
                  >
                    <option value="ssh-key">ssh-key</option>
                    <option value="password">password</option>
                  </select>
                </label>
              </div>
              {form.appHostAuthMode === "password" ? (
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appHostUsername}>App host username</InfoLabel>
                    <input
                      className={inputClassName(Boolean(fieldError("External app host username and password are required together.")))}
                      value={form.appHostUsername}
                      onChange={bindText("appHostUsername")}
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appHostPassword}>App host password</InfoLabel>
                    <input
                      className={inputClassName(Boolean(fieldError("External app host username and password are required together.")))}
                      type="password"
                      value={form.appHostPassword}
                      onChange={bindText("appHostPassword")}
                    />
                    <FieldHint message={fieldError("External app host username and password are required together.")} />
                  </label>
                </div>
              ) : (
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appHostSshKeyPath}>App host SSH key path</InfoLabel>
                    <input
                      className={inputClassName(Boolean(fieldError("External app host SSH key path is required.")))}
                      value={form.appHostSshKeyPath}
                      onChange={bindText("appHostSshKeyPath")}
                    />
                    <FieldHint message={fieldError("External app host SSH key path is required.")} />
                  </label>
                </div>
              )}
            </>
          ) : null}
          <label className="field-label">
            <InfoLabel info={FIELD_INFO.appEnv}>App env</InfoLabel>
            <textarea
              className="editor-textarea plane-form-textarea"
              value={form.appEnvText}
              onChange={bindText("appEnvText")}
            />
          </label>
          {form.appVolumeEnabled ? (
            <>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeName}>App volume name</InfoLabel>
                  <input
                    className="text-input"
                    value={form.appVolumeName}
                    onChange={bindText("appVolumeName")}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeType}>App volume type</InfoLabel>
                  <select
                    className="text-input"
                    value={form.appVolumeType}
                    onChange={bindText("appVolumeType")}
                  >
                    <option value="persistent">persistent</option>
                    <option value="ephemeral">ephemeral</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeSizeGb}>App volume size GB</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="1"
                    value={form.appVolumeSizeGb}
                    onChange={bindNumber("appVolumeSizeGb")}
                  />
                </label>
              </div>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeMountPath}>App volume mount path</InfoLabel>
                  <input
                    className="text-input"
                    value={form.appVolumeMountPath}
                    onChange={bindText("appVolumeMountPath")}
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appVolumeAccess}>App volume access</InfoLabel>
                  <select
                    className="text-input"
                    value={form.appVolumeAccess}
                    onChange={bindText("appVolumeAccess")}
                  >
                    <option value="rw">rw</option>
                    <option value="ro">ro</option>
                  </select>
                </label>
              </div>
            </>
          ) : null}

          <div className="plane-form-section-header" style={{ marginTop: 20 }}>
            <div className="section-label">Additional apps</div>
            <p className="plane-form-section-copy">
              Add extra plane-scoped app containers. External app host remains primary-app only.
            </p>
          </div>
          <div style={{ display: "flex", justifyContent: "flex-end", marginBottom: 12 }}>
            <button className="ghost-button" type="button" onClick={addExtraApp}>
              Add app
            </button>
          </div>
          {(Array.isArray(form.extraApps) ? form.extraApps : []).map((entry, index) => (
            <div key={`extra-app-${index}`} className="plane-form-section" style={{ marginTop: 12 }}>
              <div
                className="plane-form-grid plane-form-grid-extra-app-heading"
              >
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.extraAppName}>App name</InfoLabel>
                  <input
                    className="text-input"
                    value={entry.name}
                    onChange={(event) =>
                      updateExtraApp(index, { name: event.target.value })
                    }
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appImage}>App image</InfoLabel>
                  <input
                    className="text-input"
                    value={entry.image}
                    onChange={(event) =>
                      updateExtraApp(index, { image: event.target.value })
                    }
                  />
                </label>
                <button className="ghost-button" type="button" onClick={() => removeExtraApp(index)}>
                  Remove
                </button>
              </div>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appStartType}>App start type</InfoLabel>
                  <select
                    className="text-input"
                    value={entry.startType}
                    onChange={(event) =>
                      updateExtraApp(index, { startType: event.target.value })
                    }
                  >
                    <option value="script">script</option>
                    <option value="command">command</option>
                  </select>
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appStartValue}>
                    {entry.startType === "script" ? "App script ref" : "App command"}
                  </InfoLabel>
                  <input
                    className="text-input"
                    value={entry.startValue}
                    onChange={(event) =>
                      updateExtraApp(index, { startValue: event.target.value })
                    }
                  />
                </label>
              </div>
              <div className="plane-form-grid">
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appHostPort}>App host port</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="0"
                    value={entry.hostPort}
                    onChange={(event) =>
                      updateExtraApp(index, { hostPort: event.target.value })
                    }
                  />
                </label>
                <label className="field-label">
                  <InfoLabel info={FIELD_INFO.appContainerPort}>App container port</InfoLabel>
                  <input
                    className="text-input"
                    type="number"
                    min="1"
                    value={entry.containerPort}
                    onChange={(event) =>
                      updateExtraApp(index, { containerPort: event.target.value })
                    }
                  />
                </label>
                {form.topologyEnabled ? (
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appNode}>App node</InfoLabel>
                    <input
                      className="text-input"
                      value={entry.node}
                      onChange={(event) =>
                        updateExtraApp(index, { node: event.target.value })
                      }
                    />
                  </label>
                ) : null}
              </div>
              <label className="field-label">
                <InfoLabel info={FIELD_INFO.appEnv}>App env</InfoLabel>
                <textarea
                  className="editor-textarea plane-form-textarea"
                  value={entry.envText}
                  onChange={(event) =>
                    updateExtraApp(index, { envText: event.target.value })
                  }
                />
              </label>
              <div className="plane-form-grid">
                <label className="field-label plane-checkbox">
                  <input
                    type="checkbox"
                    checked={Boolean(entry.volumeEnabled)}
                    onChange={(event) =>
                      updateExtraApp(index, { volumeEnabled: event.target.checked })
                    }
                  />
                  <InfoLabel info={FIELD_INFO.appVolumeEnabled} className="field-label-inline">
                    App volume
                  </InfoLabel>
                </label>
              </div>
              {entry.volumeEnabled ? (
                <div className="plane-form-grid">
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appVolumeName}>App volume name</InfoLabel>
                    <input
                      className="text-input"
                      value={entry.volumeName}
                      onChange={(event) =>
                        updateExtraApp(index, { volumeName: event.target.value })
                      }
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appVolumeSizeGb}>App volume size GB</InfoLabel>
                    <input
                      className="text-input"
                      type="number"
                      min="1"
                      value={entry.volumeSizeGb}
                      onChange={(event) =>
                        updateExtraApp(index, { volumeSizeGb: event.target.value })
                      }
                    />
                  </label>
                  <label className="field-label">
                    <InfoLabel info={FIELD_INFO.appVolumeMountPath}>App volume mount path</InfoLabel>
                    <input
                      className="text-input"
                      value={entry.volumeMountPath}
                      onChange={(event) =>
                        updateExtraApp(index, { volumeMountPath: event.target.value })
                      }
                    />
                  </label>
                </div>
              ) : null}
            </div>
          ))}
        </AdvancedSection>
      ) : null}

      <AdvancedSection
        title="Hooks"
        description="Run an optional post-deploy script after the plane has been materialized."
      >
        <label className="field-label">
          <InfoLabel info={FIELD_INFO.postDeployScript}>Post-deploy script</InfoLabel>
          <input className="text-input" value={form.postDeployScript} onChange={bindText("postDeployScript")} />
        </label>
      </AdvancedSection>
    </div>
  );
}

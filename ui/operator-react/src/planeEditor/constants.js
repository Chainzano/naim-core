

export const DEFAULT_SUPPORTED_RESPONSE_LANGUAGES = ["en", "de", "uk", "ru"];

export const TURBOQUANT_DEFAULT_CACHE_TYPE_K = "turbo4";

export const TURBOQUANT_DEFAULT_CACHE_TYPE_V = "turbo4";

export const TURBOQUANT_CACHE_TYPES = ["f16", "turbo3", "turbo4"];

export const VLLM_KV_CACHE_DTYPES = [
  "auto",
  "fp8",
  "fp8_e4m3",
  "fp8_e5m2",
  "turboquant_k8v4",
  "turboquant_4bit_nc",
  "turboquant_k3v4_nc",
  "turboquant_3bit_nc",
];

export const CONTEXT_COMPRESSION_DEFAULT_MODE = "auto";

export const CONTEXT_COMPRESSION_DEFAULT_TARGET = "dialog_and_knowledge";

export const CONTEXT_COMPRESSION_DEFAULT_MEMORY_PRIORITY = "balanced";

export const VOICE_LISTENER_DEFAULT_WAKE_PHRASE = "Hey Naim";

export const VOICE_LISTENER_DEFAULT_LANGUAGE = "auto";

export const VOICE_LISTENER_DEFAULT_MOUNT_PATH = "/models/whisper/model.bin";

export const VOICE_MAKER_DEFAULT_ENGINE = "qwen3-tts-vllm-omni";

export const VOICE_MAKER_DEFAULT_LANGUAGE = "ru";

export const VOICE_MAKER_DEFAULT_PROFILE = "female-neutral-v1";

export const VOICE_MAKER_DEFAULT_LANGUAGES = ["ru", "en", "de"];

export const VOICE_MAKER_DEFAULT_MOUNT_PATH = "/models/qwen3-tts";

export const VOICE_MAKER_DEFAULT_CODEC_CHUNK_FRAMES = 8;

export const VOICE_MAKER_DEFAULT_INITIAL_CODEC_CHUNK_FRAMES = 1;

export const VOICE_MAKER_DEFAULT_CODEC_CHUNK_RAMP = [1, 2, 4, 8];

export const VOICE_MAKER_DEFAULT_CODEC_LEFT_CONTEXT_FRAMES = 72;

export const VOICE_MAKER_DEFAULT_ACTIVE_STREAM_WINDOW = 2;

export const VOICE_MAKER_DEFAULT_MAX_NUM_SEQS = 4;

export const VOICE_MAKER_DEFAULT_PREWARM_PROFILE = "representative";

export const WEBGATEWAY_DEFAULT_MAX_SEARCH_RESULTS = 8;

export const WEBGATEWAY_DEFAULT_MAX_FETCH_BYTES = 262144;

export const WEBGATEWAY_DEFAULT_MAX_BROWSER_SESSIONS = 16;

export const WEBGATEWAY_DEFAULT_SESSION_IDLE_TIMEOUT_SECONDS = 900;

export function normalizeTurboQuantCacheType(value, fallback) {
  const normalized = String(value || "").trim();
  return TURBOQUANT_CACHE_TYPES.includes(normalized) ? normalized : fallback;
}

// placement.services: the plane services that can run on their own node. Skills
// follow the app; the others follow the execution node. The interaction and
// web gateway services always run on the execution node (they call the infer
// service by its container name).
export const SERVICE_NODE_FIELDS = [
  { service: "app", field: "appNode", label: "App node", follows: "execution node" },
  { service: "skills", field: "skillsNode", label: "Skills node", follows: "app node" },
  { service: "office", field: "officeNode", label: "Office node", follows: "execution node" },
];

export const FIELD_INFO = {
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
  officeEnabled: "Run the agent office of the plane: an orchestrator, agents with roles and one task board. Applications such as SampleApp can also ask the office for a turn of a role.",
  officeMaxAgents: "The office starts at most this number of agents (1 to 32).",
  officeMaxActiveWorkers: "At most this number of agents work at the same time (1 to 16). An application task also takes one place.",
  officeRolePriority: "0 is the most important role. A free agent takes the ready task of the role with the lowest number first; equal numbers go by age.",
  officeAgents: "Describe each agent in free text: name, character, manner of speech, emoji, look. The office model makes the agent profile from the text when the office starts; the clients of the plane show the agent with it. A text without a role is a universal agent that takes the tasks of each role without fixed agents. A text with a role goes to the next agent of that role. The text changes only the manner and the look, not the tools or the rules.",
  officeRoleAgents: "A fixed number of agents of the role. The office keeps exactly this number, removes free extra agents and gives the tasks of the role only to them. For SampleApp, use the number of Head workers of the role. Empty: the office starts agents when tasks wait.",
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
  skipKnowledgeMerge: "Do not merge the knowledge replica of this plane into the canonical Knowledge Vault. This setting does not control access: plane APIs always need a credential. Secured Connection sets it.",
  factorySkillIds: "Select Skills Factory skills to attach to this plane. The plane uses the current approved version of each skill.",
  runtimeEngine: "Runtime implementation used by infer and worker services.",
  distributedBackend: "Execution backend of vLLM: mp, ray, or local. llama.cpp planes have no backend: each infer replica runs llama-server on the GPUs of its workers on one node.",
  tensorParallelSize: "Number of GPU shards used by vLLM tensor parallelism.",
  pipelineParallelSize: "Number of pipeline stages used by vLLM pipeline parallelism.",
  vllmDtype: "vLLM model dtype. auto lets vLLM choose the model default.",
  vllmTokenizerMode: "vLLM tokenizer mode. auto uses the Hugging Face tokenizer; some models need their own mode, for example inkling.",
  vllmQuantization: "Optional vLLM weight quantization backend. Leave blank unless the selected model requires one.",
  vllmKvCacheDtype: "vLLM KV cache dtype. TurboQuant sets this to turboquant_k8v4 by default.",
  vllmKvCacheMemoryBytes: "Optional explicit vLLM KV cache pool size in bytes. Use it to cap preallocated KV memory when TurboQuant otherwise converts savings into excessive token capacity.",
  vllmTrustRemoteCode: "Allow vLLM to execute model repository custom code. Enable only for trusted model sources.",
  vllmReasoningParser: "Optional vLLM reasoning parser passed to the OpenAI-compatible server.",
  reasoningLimitsEnabled:
    "Bound the reasoning tokens of a request in the instant and standard modes. The high mode always reasons without a limit.",
  reasoningInstantBudget: "Reasoning tokens for a request in the instant mode: the fastest answer.",
  reasoningStandardBudget: "Reasoning tokens for a request in the standard mode, the default mode of a request.",
  reasoningEndText:
    "Sentence that the model writes when a limit ends its reasoning, before the answer. vLLM and llama.cpp add their reasoning end marker.",
  vllmToolCallParser: "Optional vLLM tool-call parser used with automatic tool choice.",
  vllmEnableAutoToolChoice: "Enable vLLM automatic tool selection. Requires a tool-call parser.",
  vllmLanguageModelOnly: "Start multimodal-capable models in language-model-only mode for text-first deployments.",
  prefixCachingEnabled: "Reuse matching prompt prefixes between requests (vLLM prefix cache, llama.cpp prompt cache). Managed inference requires it off, so that no data of one request stays for the next. On vLLM, also disable it when a hybrid or Mamba model uses MTP and its aligned cache block exceeds the scheduler token limit.",
  vllmPrefixMatchUnit: "0 uses the vLLM default. A smaller value can reuse shorter shared prompts. The value must divide the model cache block size.",
  vllmTunedConfigEnabled: "Enable a plane-managed vLLM MoE tuned config folder. Use this for hardware-specific fused-MoE JSON configs generated on the target GPU.",
  vllmTunedConfigFolder: "Folder mounted into the vLLM runtime as VLLM_TUNED_CONFIG_FOLDER. The tuner writes device-specific JSON files here.",
  mtpEnabled: "Use the model multi-token prediction layer for verified speculative decoding. Enable this only when the model contains MTP weights.",
  mtpTokens: "Maximum number of MTP draft tokens. One token is the stable setting for models with one MTP layer.",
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
  workerNodes:
    "Node of each worker, in worker order (gpu-a, gpu-b). Empty: all workers run on the execution node.",
  serviceNodes:
    "Node of a plane service. Put the services that keep data on the storage node. Empty: the default node.",
  placementMode: "Scheduler placement strategy for workers.",
  shareMode: "Whether workers expect exclusive or shared GPU access.",
  gpuFraction: "Fraction of one GPU reserved per worker when shared placement is used.",
  memoryCapMb: "Requested host memory cap per worker instance.",
  workerImage: "Custom worker container image for compute or non-default runtimes.",
  workerStartType: "How the worker process is started inside the container.",
  workerStartValue: "Script reference or command executed when the worker container starts.",
  workerGpuDevice:
    "GPU of the execution node for the workers: one device for all workers (1), or one device for each worker (2, 3).",
  workerEnv: "Extra environment variables injected into worker containers.",
  workerStorageEnabled: "Add a writable private volume for worker runtime files.",
  workerStorageSizeGb: "Size of the worker private volume in gigabytes.",
  workerStorageMountPath: "Mount path for the worker private volume inside the container.",
  inferImage: "Custom infer container image that replaces the default infer runtime image.",
  inferStartType: "How the infer process is started inside the container.",
  inferStartValue: "Script reference or command executed when the infer container starts.",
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
  sharedDiskGb: "Size of the shared plane disk mounted into services that need common state.",
  appEnv: "Extra environment variables injected into the app container.",
  appStorageEnabled: "Add a writable private volume for the app container.",
  appStorageSizeGb: "Size of the app private volume in gigabytes.",
  appStorageMountPath: "Mount path for the app private volume inside the container.",
  postDeployScript: "Optional script run after the plane has been materialized and runtime services are up.",
};

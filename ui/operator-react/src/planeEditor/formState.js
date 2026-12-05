import { officeFormFields } from "./office.js";
import { DEFAULT_MODEL_AUTHORING_EFFECTS, normalizeModelAuthoringEffects } from "./skillPrograms.js";
import { CONTEXT_COMPRESSION_DEFAULT_MEMORY_PRIORITY, CONTEXT_COMPRESSION_DEFAULT_MODE, CONTEXT_COMPRESSION_DEFAULT_TARGET, TURBOQUANT_DEFAULT_CACHE_TYPE_K, TURBOQUANT_DEFAULT_CACHE_TYPE_V, VLLM_KV_CACHE_DTYPES, VOICE_LISTENER_DEFAULT_LANGUAGE, VOICE_LISTENER_DEFAULT_MOUNT_PATH, VOICE_LISTENER_DEFAULT_WAKE_PHRASE, VOICE_MAKER_DEFAULT_ACTIVE_STREAM_WINDOW, VOICE_MAKER_DEFAULT_CODEC_CHUNK_FRAMES, VOICE_MAKER_DEFAULT_CODEC_CHUNK_RAMP, VOICE_MAKER_DEFAULT_CODEC_LEFT_CONTEXT_FRAMES, VOICE_MAKER_DEFAULT_INITIAL_CODEC_CHUNK_FRAMES, VOICE_MAKER_DEFAULT_LANGUAGE, VOICE_MAKER_DEFAULT_MAX_NUM_SEQS, VOICE_MAKER_DEFAULT_MOUNT_PATH, VOICE_MAKER_DEFAULT_PREWARM_PROFILE, VOICE_MAKER_DEFAULT_PROFILE, WEBGATEWAY_DEFAULT_MAX_BROWSER_SESSIONS, WEBGATEWAY_DEFAULT_MAX_FETCH_BYTES, WEBGATEWAY_DEFAULT_MAX_SEARCH_RESULTS, WEBGATEWAY_DEFAULT_SESSION_IDLE_TIMEOUT_SECONDS, normalizeTurboQuantCacheType } from "./constants.js";
import { appEntryFromDesiredState, chooseDefaultPlaneNode, deriveExecutionNodeFromDesiredStateV2, deriveServedModelName, deriveServerName, normalizeShareModeGpuFraction, normalizeTopologyNodes, normalizeWorkerAssignments, renderEnvText, syncDerivedPlaneFields } from "./formHelpers.js";

export function isDesiredStateV2(value) {
  return Boolean(value && typeof value === "object" && value.version === 2);
}

export function buildNewPlaneFormState() {
  return syncDerivedPlaneFields({
    planeName: "new-plane",
    skillsEnabled: false,
    programsEnabled: false,
    modelAuthoringEnabled: true,
    modelAuthoringEffects: [...DEFAULT_MODEL_AUTHORING_EFFECTS],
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
    securedConnectionEnabled: false,
    securedConnectionUserIds: [],
    maglevServiceEnabled: false,
    planeMode: "llm",
    skipKnowledgeMerge: false,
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
    distributedBackend: "mp",
    tensorParallelSize: 1,
    pipelineParallelSize: 1,
    vllmDtype: "auto",
    vllmTokenizerMode: "auto",
    vllmQuantization: "",
    vllmKvCacheDtype: "auto",
    vllmTrustRemoteCode: false,
    vllmReasoningParser: "",
    vllmToolCallParser: "",
    vllmEnableAutoToolChoice: false,
    vllmLanguageModelOnly: false,
    prefixCachingEnabled: true,
    vllmPrefixMatchUnit: 0,
    vllmTunedConfigEnabled: false,
    vllmTunedConfigFolder: "",
    mtpEnabled: false,
    mtpTokens: 1,
    reasoningLimitsEnabled: false,
    reasoningInstantBudget: 128,
    reasoningStandardBudget: 192,
    reasoningEndText: "",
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
    // Additional plane models (desired-state v2 `models`) and the interaction
    // profiles, kept as desired-state values.
    models: [],
    interactionProfiles: {},
    // The agent office: see office.js.
    ...officeFormFields(null),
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
    models: Array.isArray(value?.models)
      ? value.models.filter((item) => item && typeof item === "object")
      : [],
    interactionProfiles:
      value?.interaction?.profiles && typeof value.interaction.profiles === "object"
        ? value.interaction.profiles
        : {},
    ...officeFormFields(value),
    skillsEnabled: Boolean(value?.skills?.enabled),
    programsEnabled: Boolean(value?.skills?.programs?.enabled),
    modelAuthoringEnabled: value?.skills?.programs?.model_authoring?.enabled ?? true,
    modelAuthoringEffects: Array.isArray(value?.skills?.programs?.model_authoring?.allowed_effects)
      ? normalizeModelAuthoringEffects(value.skills.programs.model_authoring.allowed_effects)
      : [...DEFAULT_MODEL_AUTHORING_EFFECTS],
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
    securedConnectionEnabled: Boolean(securedConnection?.enabled),
    securedConnectionUserIds: Array.isArray(securedConnection?.user_ids)
      ? securedConnection.user_ids.filter((item) => typeof item === "string" && item)
      : [],
    planeMode: value?.plane_mode || defaults.planeMode,
    skipKnowledgeMerge: Boolean(value?.protected),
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
      runtime.engine === "vllm"
        ? runtime.distributed_backend || defaults.distributedBackend
        : defaults.distributedBackend,
    tensorParallelSize: Number(runtime.tensor_parallel_size ?? defaults.tensorParallelSize),
    pipelineParallelSize: Number(runtime.pipeline_parallel_size ?? defaults.pipelineParallelSize),
    vllmDtype: runtime.dtype || defaults.vllmDtype,
    vllmTokenizerMode: runtime.tokenizer_mode || defaults.vllmTokenizerMode,
    vllmQuantization: runtime.quantization || "",
    vllmKvCacheDtype: VLLM_KV_CACHE_DTYPES.includes(runtime.kv_cache_dtype)
      ? runtime.kv_cache_dtype
      : defaults.vllmKvCacheDtype,
    vllmTrustRemoteCode: Boolean(runtime.trust_remote_code),
    vllmReasoningParser: runtime.reasoning_parser || defaults.vllmReasoningParser,
    vllmToolCallParser: runtime.tool_call_parser || defaults.vllmToolCallParser,
    vllmEnableAutoToolChoice: Boolean(runtime.enable_auto_tool_choice),
    vllmLanguageModelOnly: Boolean(runtime.language_model_only),
    prefixCachingEnabled: runtime.enable_prefix_caching ?? true,
    vllmPrefixMatchUnit: Number(runtime.prefix_match_unit ?? defaults.vllmPrefixMatchUnit),
    vllmTunedConfigEnabled: Boolean(runtime.vllm_tuned_config_folder),
    vllmTunedConfigFolder: runtime.vllm_tuned_config_folder || "",
    mtpEnabled: runtime.speculative_config?.method === "mtp",
    mtpTokens: Number(runtime.speculative_config?.num_speculative_tokens ?? 1),
    reasoningLimitsEnabled: Boolean(value?.interaction?.reasoning),
    reasoningInstantBudget: Number(
      value?.interaction?.reasoning?.instant_budget ?? defaults.reasoningInstantBudget,
    ),
    reasoningStandardBudget: Number(
      value?.interaction?.reasoning?.standard_budget ?? defaults.reasoningStandardBudget,
    ),
    reasoningEndText: runtime.reasoning_end_text || defaults.reasoningEndText,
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
    workerGpuDevice: Array.isArray(worker.gpu_devices)
      ? worker.gpu_devices.join(", ")
      : worker.gpu_device || "",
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

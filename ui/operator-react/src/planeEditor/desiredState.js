import { buildOfficeDesiredState } from "./office.js";
import { buildSkillProgramsState } from "./skillPrograms.js";
import { CONTEXT_COMPRESSION_DEFAULT_MEMORY_PRIORITY, CONTEXT_COMPRESSION_DEFAULT_MODE, CONTEXT_COMPRESSION_DEFAULT_TARGET, DEFAULT_SUPPORTED_RESPONSE_LANGUAGES, TURBOQUANT_DEFAULT_CACHE_TYPE_K, TURBOQUANT_DEFAULT_CACHE_TYPE_V, VOICE_LISTENER_DEFAULT_LANGUAGE, VOICE_LISTENER_DEFAULT_MOUNT_PATH, VOICE_LISTENER_DEFAULT_WAKE_PHRASE, VOICE_MAKER_DEFAULT_ACTIVE_STREAM_WINDOW, VOICE_MAKER_DEFAULT_CODEC_CHUNK_FRAMES, VOICE_MAKER_DEFAULT_CODEC_LEFT_CONTEXT_FRAMES, VOICE_MAKER_DEFAULT_ENGINE, VOICE_MAKER_DEFAULT_INITIAL_CODEC_CHUNK_FRAMES, VOICE_MAKER_DEFAULT_LANGUAGE, VOICE_MAKER_DEFAULT_LANGUAGES, VOICE_MAKER_DEFAULT_MAX_NUM_SEQS, VOICE_MAKER_DEFAULT_MOUNT_PATH, VOICE_MAKER_DEFAULT_PREWARM_PROFILE, VOICE_MAKER_DEFAULT_PROFILE, WEBGATEWAY_DEFAULT_MAX_BROWSER_SESSIONS, WEBGATEWAY_DEFAULT_MAX_FETCH_BYTES, WEBGATEWAY_DEFAULT_MAX_SEARCH_RESULTS, WEBGATEWAY_DEFAULT_SESSION_IDLE_TIMEOUT_SECONDS, normalizeTurboQuantCacheType } from "./constants.js";
import { mtpControlsAvailable, reasoningControlsAvailable } from "./validation.js";
import { buildDesiredStateAppFromEntry, deriveServedModelName, deriveServerName, normalizeShareModeGpuFraction, parseEnvText, parseGpuMemoryText, parseNumber, splitWorkerGpuDevices } from "./formHelpers.js";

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
    protected: Boolean(form.skipKnowledgeMerge || form.securedConnectionEnabled),
    runtime: {
      engine: form.planeMode === "compute" ? "custom" : form.runtimeEngine || "llama.cpp",
      gpu_backend: form.gpuBackend || "cuda",
      workers: parseNumber(form.workers, 1),
      ...(form.planeMode === "llm" && form.runtimeEngine === "vllm"
        ? {
            distributed_backend:
              form.distributedBackend === "ray" || form.distributedBackend === "local"
                ? form.distributedBackend
                : "mp",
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
    // Both engines: managed inference needs the cache off (no data of one
    // request stays for the next).
    desiredState.runtime.enable_prefix_caching = Boolean(form.prefixCachingEnabled);
    if (form.runtimeEngine === "vllm") {
      if (Number(form.maxNumBatchedTokens) > 0) {
        desiredState.runtime.max_num_batched_tokens = Math.trunc(
          Number(form.maxNumBatchedTokens),
        );
      }
      desiredState.runtime.tensor_parallel_size = parseNumber(form.tensorParallelSize, 1);
      desiredState.runtime.pipeline_parallel_size = parseNumber(form.pipelineParallelSize, 1);
      desiredState.runtime.dtype = String(form.vllmDtype || "auto").trim() || "auto";
      const tokenizerMode = String(form.vllmTokenizerMode || "auto").trim() || "auto";
      if (tokenizerMode !== "auto") {
        desiredState.runtime.tokenizer_mode = tokenizerMode;
      }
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
      if (form.prefixCachingEnabled && Number(form.vllmPrefixMatchUnit) > 0) {
        desiredState.runtime.prefix_match_unit = Number(form.vllmPrefixMatchUnit);
      }
      if (
        form.vllmTunedConfigEnabled &&
        String(form.vllmTunedConfigFolder || "").trim()
      ) {
        desiredState.runtime.vllm_tuned_config_folder =
          String(form.vllmTunedConfigFolder || "").trim();
      }
    }
    if (mtpControlsAvailable(form) && form.mtpEnabled) {
      desiredState.runtime.speculative_config = {
        method: "mtp",
        num_speculative_tokens: parseNumber(form.mtpTokens, 1),
      };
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
    if (reasoningControlsAvailable(form) && String(form.reasoningEndText || "").trim()) {
      desiredState.runtime = desiredState.runtime || {};
      desiredState.runtime.reasoning_end_text = String(form.reasoningEndText).trim();
    }
    if (reasoningControlsAvailable(form) && form.reasoningLimitsEnabled) {
      desiredState.interaction.reasoning = {
        instant_budget: parseNumber(form.reasoningInstantBudget, 128),
        standard_budget: parseNumber(form.reasoningStandardBudget, 192),
      };
    }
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
        ...(buildSkillProgramsState(form) ? { programs: buildSkillProgramsState(form) } : {}),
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
        engine: VOICE_MAKER_DEFAULT_ENGINE,
        language:
          String(form.voiceMakerLanguage || "").trim() ||
          VOICE_MAKER_DEFAULT_LANGUAGE,
        voice_profile:
          String(form.voiceMakerProfile || "").trim() ||
          VOICE_MAKER_DEFAULT_PROFILE,
        supported_languages: VOICE_MAKER_DEFAULT_LANGUAGES,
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
        format: "pcm_s16le",
        model: {
          name: String(form.voiceMakerModelRef || "").trim() || "qwen3-tts",
          source,
          mount_path:
            String(form.voiceMakerModelMountPath || "").trim() ||
            VOICE_MAKER_DEFAULT_MOUNT_PATH,
          env: "QWEN3_TTS_MODEL_PATH",
          required: true,
        },
        env: {
          HOST: "0.0.0.0",
          PORT: "18150",
          NAIM_VOICE_MAKER_ENGINE: VOICE_MAKER_DEFAULT_ENGINE,
          NAIM_VOICE_MAKER_LANGUAGE:
            String(form.voiceMakerLanguage || "").trim() ||
            VOICE_MAKER_DEFAULT_LANGUAGE,
          QWEN3_TTS_VOICE_PROFILE:
            String(form.voiceMakerProfile || "").trim() ||
            VOICE_MAKER_DEFAULT_PROFILE,
          QWEN3_TTS_SUPPORTED_LANGUAGES: VOICE_MAKER_DEFAULT_LANGUAGES.join(","),
          QWEN3_TTS_CUSTOM_VOICE_DIR: "/naim/private/voice-profiles/precomputed",
          SPEAKER_SAMPLES_DIR: "/naim/private/voice-profiles/uploaded",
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
      desiredState.resources.voice_maker = {
        gpu_enabled: true,
        gpu_fraction: 0.35,
        memory_cap_mb: 16384,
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
    const workerGpuDevices = splitWorkerGpuDevices(form.workerGpuDevice);
    if (workerGpuDevices.length === 1) {
      desiredState.worker.gpu_device = workerGpuDevices[0];
    } else if (workerGpuDevices.length > 1) {
      desiredState.worker.gpu_devices = workerGpuDevices;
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

  // Additional models and interaction profiles: the form keeps them as
  // desired-state values, so a save does not remove them.
  if (form.planeMode === "llm" && Array.isArray(form.models) && form.models.length > 0) {
    desiredState.models = form.models;
  }
  if (
    desiredState.interaction &&
    form.interactionProfiles &&
    Object.keys(form.interactionProfiles).length > 0
  ) {
    desiredState.interaction.profiles = form.interactionProfiles;
  }
  const office = buildOfficeDesiredState(form);
  if (office) {
    desiredState.office = office;
  }

  return desiredState;
}

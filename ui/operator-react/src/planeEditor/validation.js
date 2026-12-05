import { parseNumber, splitWorkerGpuDevices } from "./formHelpers.js";
import { validateOfficeForm } from "./office.js";
import { validatePlaneModels } from "./planeModels.js";

export const RESPONSE_FEATURES = [
  { key: "responseStreamingEnabled", name: "response_streaming_enabled", label: "Response streaming", defaultValue: true },
  { key: "actionExplanationsEnabled", name: "action_explanations_enabled", label: "Action explanations", defaultValue: false },
  { key: "thinkingEnabled", name: "thinking_enabled", label: "Thinking", defaultValue: false },
  { key: "reasoningSummariesEnabled", name: "reasoning_summaries_enabled", label: "Reasoning summaries", defaultValue: false },
];

export const RESPONSE_SKILL_REQUIREMENT = "Public responses require Skills and an attached response Skill.";

export function responseFeatureRequirements(form) {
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

export const REASONING_BUDGET_MIN = 64;
export const REASONING_BUDGET_MAX = 2048;
export const REASONING_BUDGET_STEP = 32;

// Reasoning limits are a plane setting of every LLM plane. vLLM and
// llama.cpp apply them in their own way.
export function reasoningControlsAvailable(form) {
  return form?.planeMode === "llm";
}

// MTP speculative decoding runs in vLLM and in llama-server.
export function mtpControlsAvailable(form) {
  return (
    form?.planeMode === "llm" &&
    (form?.runtimeEngine === "vllm" || form?.runtimeEngine === "llama.cpp")
  );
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
    if (reasoningControlsAvailable(form) && form?.reasoningLimitsEnabled) {
      const instant = Number(form?.reasoningInstantBudget);
      const standard = Number(form?.reasoningStandardBudget);
      const valid = (value) =>
        Number.isInteger(value) &&
        value >= REASONING_BUDGET_MIN &&
        value <= REASONING_BUDGET_MAX;
      if (!valid(instant) || !valid(standard) || instant > standard) {
        errors.push(
          `Reasoning limits must be from ${REASONING_BUDGET_MIN} to ${REASONING_BUDGET_MAX} tokens, and instant must not exceed standard.`,
        );
      }
    }
    const reasoningEndText = String(form?.reasoningEndText || "").trim();
    if (
      reasoningControlsAvailable(form) &&
      reasoningEndText &&
      (reasoningEndText.length > 160 || /[<\u0000-\u001f]/.test(reasoningEndText))
    ) {
      errors.push("The reasoning closing phrase must be one line of at most 160 characters without markup.");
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
      mtpControlsAvailable(form) &&
      form?.mtpEnabled &&
      parseNumber(form?.mtpTokens, 0) < 1
    ) {
      errors.push("MTP draft token count must be at least 1.");
    }
    if (form?.runtimeEngine === "vllm" && form?.prefixCachingEnabled) {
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
  const workerGpuDevices = splitWorkerGpuDevices(form?.workerGpuDevice);
  if (workerGpuDevices.length > 1 && workerGpuDevices.length !== Number(form?.workers || 0)) {
    errors.push("Give one worker GPU device for all workers, or one for each worker.");
  }
  if (
    form?.placementMode === "manual" &&
    workerGpuDevices.length === 0 &&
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

  errors.push(...validatePlaneModels(form || {}));
  errors.push(...validateOfficeForm(form || {}));

  return { errors, warnings };
}

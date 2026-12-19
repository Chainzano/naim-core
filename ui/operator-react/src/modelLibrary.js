export const MODEL_LIBRARY_FORMAT_OPTIONS = [
  { value: "source", label: "Source files" },
  { value: "gguf", label: "GGUF" },
  { value: "safetensors", label: "safetensors" },
  { value: "model-directory", label: "Model directory" },
  { value: "tts/qwen3-tts", label: "Qwen3-TTS" },
];

// How a storage node gets the files of a Hugging Face source.
export const MODEL_DOWNLOAD_TRANSPORT_OPTIONS = [
  { value: "xet", label: "Hugging Face client (Xet)" },
  { value: "http", label: "HTTP with resume" },
];

export function modelDownloadTransportLabel(transport) {
  const option = MODEL_DOWNLOAD_TRANSPORT_OPTIONS.find((item) => item.value === transport);
  return option ? option.label : MODEL_DOWNLOAD_TRANSPORT_OPTIONS[0].label;
}

export const MODEL_LIBRARY_GGUF_QUANTIZATIONS = [
  "Q8_0",
  "Q5_K_M",
  "Q4_K_M",
  "IQ4_NL",
];

export const MODEL_LIBRARY_VLLM_FP8_SCALE_QUANTIZATION = "vllm_fp8_scales";

export const MODEL_LIBRARY_QUANTIZATION_FILTERS = [
  "base",
  ...MODEL_LIBRARY_GGUF_QUANTIZATIONS,
  "VLLM_FP8_SCALES",
];

export function countModelsUsedByRunningPlanes(planes) {
  const modelKeys = new Set();
  for (const plane of planes) {
    if (plane?.state !== "running") {
      continue;
    }
    for (const model of plane.model_refs || []) {
      const key = String(model?.source_path || model?.name || "").trim();
      if (key) {
        modelKeys.add(key);
      }
    }
  }
  return modelKeys.size;
}

export function canAutomaticallySelectModel(item) {
  if (item?.model_status === "experimental" ||
      item?.automatic_selection_eligible === false)
    return false;
  if (item?.source_run_id)
    return item?.acceptance?.status === "accepted" &&
           item?.automatic_selection_eligible === true;
  return true;
}

export function normalizeModelDownloadSourceUrls(value) {
  if (Array.isArray(value)) {
    return value.map((item) => String(item || "").trim()).filter(Boolean);
  }
  return String(value || "")
    .split(/\r?\n/)
    .map((item) => item.trim())
    .filter(Boolean);
}

export function detectModelSourceFormat(value) {
  const sourceUrls = normalizeModelDownloadSourceUrls(value);
  if (sourceUrls.length === 0) {
    return "unknown";
  }
  let sawGguf = false;
  let sawSafetensors = false;
  for (const sourceUrl of sourceUrls) {
    const normalized = String(sourceUrl).toLowerCase().split(/[?#]/, 1)[0];
    if (normalized.endsWith(".gguf")) {
      sawGguf = true;
      continue;
    }
    if (normalized.endsWith(".safetensors")) {
      sawSafetensors = true;
      continue;
    }
    if (
      normalized.endsWith(".json") ||
      normalized.endsWith(".model") ||
      normalized.endsWith(".txt") ||
      normalized.endsWith(".jinja")
    ) {
      continue;
    }
    return "unknown";
  }
  if (sawGguf && !sawSafetensors) {
    return "gguf";
  }
  if (sawSafetensors && !sawGguf) {
    return "safetensors";
  }
  return "unknown";
}

export function normalizeModelDownloadFormat(value) {
  const normalized = String(value || "").trim().toLowerCase();
  return normalized || "unknown";
}

export function shouldShowGgufConversionOptions(detectedSourceFormat, desiredFormat) {
  return (
    normalizeModelDownloadFormat(detectedSourceFormat) === "safetensors" &&
    normalizeModelDownloadFormat(desiredFormat) === "gguf"
  );
}

export function eligibleModelStorageNodes(nodes) {
  if (!Array.isArray(nodes)) {
    return [];
  }
  return nodes.filter(
    (node) =>
      node?.role_eligible === true &&
      node?.registration_state === "registered" &&
      node?.session_state === "connected" &&
      node?.node_name &&
      node?.storage_root,
  );
}

export function defaultModelDownloadTarget(modelLibrary) {
  const storageNodes = eligibleModelStorageNodes(modelLibrary?.nodes);
  if (storageNodes.length === 1) {
    return {
      targetNodeName: String(storageNodes[0].node_name || ""),
      targetRoot: "",
    };
  }
  if (Array.isArray(modelLibrary?.roots) && modelLibrary.roots.length > 0) {
    return {
      targetNodeName: "",
      targetRoot: String(modelLibrary.roots[0] || ""),
    };
  }
  return null;
}

export function modelLibraryJobProgress(job) {
  const bytesDone = Number(job?.bytes_done ?? 0);
  const bytesTotal = Number(job?.bytes_total ?? NaN);
  if (
    !Number.isFinite(bytesDone) ||
    !Number.isFinite(bytesTotal) ||
    bytesTotal <= 0 ||
    bytesTotal < bytesDone
  ) {
    return null;
  }
  return Math.max(0, Math.min(100, (bytesDone / bytesTotal) * 100));
}

// A kind that this page does not know keeps its name. It is not a download.
export function normalizeModelLibraryJobKind(value) {
  return String(value || "").trim().toLowerCase();
}

export function normalizeModelLibraryItemQuantization(value) {
  const normalized = String(value || "").trim();
  if (
    normalized.toLowerCase() === MODEL_LIBRARY_VLLM_FP8_SCALE_QUANTIZATION ||
    normalized.toLowerCase() === "vllm-fp8-scales" ||
    normalized.toLowerCase() === "vllm/fp8-scales" ||
    normalized.toLowerCase() === "fp8_scales" ||
    normalized.toLowerCase() === "fp8-scales" ||
    normalized.toLowerCase() === "fp8_scale_artifact" ||
    normalized.toLowerCase() === "fp8-scale-artifact"
  ) {
    return "VLLM_FP8_SCALES";
  }
  return MODEL_LIBRARY_QUANTIZATION_FILTERS.includes(normalized) ? normalized : "base";
}

export function formatModelLibraryDisplayName(item) {
  const quantization = normalizeModelLibraryItemQuantization(item?.quantization);
  const rawName = String(item?.name || "").trim();
  const withoutExtension = rawName.replace(/\.gguf$/i, "");
  if (quantization === "base") {
    return withoutExtension || rawName;
  }
  const escapedQuantization = quantization.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
  const normalizedSuffix = new RegExp(`-${escapedQuantization}$`, "i");
  return `${withoutExtension.replace(normalizedSuffix, "")} - ${quantization}`;
}

// "base" is a catalogue fallback, not evidence of full-precision weights.
export function modelLibraryQuantizationLabel(value) {
  const text = String(value || "").trim();
  if (!text || ["base", "unknown", "n/a"].includes(text.toLowerCase())) return "Not specified";
  if (text.toLowerCase() === "none") return "None";
  if (normalizeModelLibraryItemQuantization(text) === "VLLM_FP8_SCALES") return "FP8 scales";
  return text;
}

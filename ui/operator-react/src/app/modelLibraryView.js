import { MODEL_LIBRARY_GGUF_QUANTIZATIONS, MODEL_LIBRARY_VLLM_FP8_SCALE_QUANTIZATION, modelLibraryJobProgress, normalizeModelLibraryItemQuantization, normalizeModelLibraryJobKind } from "../modelLibrary.js";
import { compactBytes } from "./format.js";

export function modelLibraryJobStatusClass(status) {
  switch (String(status || "").toLowerCase()) {
    case "completed":
      return "is-healthy";
    case "failed":
      return "is-critical";
    case "stopped":
    case "stopping":
      return "is-warning";
    case "running":
    case "queued":
      return "is-booting";
    default:
      return "is-booting";
  }
}

export function modelLibraryJobProgressLabel(job) {
  const phase = String(job?.phase || job?.status || "").toLowerCase();
  const progress = modelLibraryJobProgress(job);
  if (progress !== null) {
    return `${Math.round(progress)}% complete`;
  }
  if (phase === "converting") {
    return "Converting to GGUF";
  }
  if (phase === "quantizing") {
    return "Quantizing GGUF";
  }
  if (phase === "cleaning") {
    return "Finalizing outputs";
  }
  if (phase === "completed") {
    return "Completed";
  }
  if (phase === "failed") {
    return "Failed";
  }
  if (phase === "stopped") {
    return "Stopped";
  }
  return "Downloading";
}

export function isActiveModelDeletion(job) {
  return normalizeModelLibraryJobKind(job?.job_kind) === "deletion" &&
    ["queued", "running"].includes(job.status);
}

export function modelDeletionSummary(job) {
  const place = job.node_name ? `the node ${job.node_name}` : "the Controller";
  if (job.status === "queued") return `Waiting for ${place}.`;
  if (job.status === "running") return `Files are being deleted on ${place}.`;
  if (job.status === "completed") return `All files were deleted on ${place}.`;
  if (job.node_name) return `The deletion on ${place} is not complete. Files can be missing on the node.`;
  const deleted = (job.deleted_paths || []).length;
  const remaining = (job.remaining_paths || []).length;
  return `Files deleted: ${deleted}. Files left: ${remaining}.`;
}

export function modelLibraryJobByteSummary(job) {
  const phase = String(job?.phase || job?.status || "").toLowerCase();
  const bytesDone = Number(job?.bytes_done ?? 0);
  const bytesTotal = Number(job?.bytes_total ?? NaN);
  if (
    Number.isFinite(bytesDone) &&
    Number.isFinite(bytesTotal) &&
    bytesTotal > 0 &&
    bytesTotal >= bytesDone
  ) {
    return `${compactBytes(bytesDone)} / ${compactBytes(bytesTotal)}`;
  }
  if (phase === "converting" || phase === "quantizing" || phase === "cleaning") {
    return "Waiting on conversion pipeline";
  }
  return `${compactBytes(bytesDone)} downloaded`;
}

export function bootstrapModelTargetPath(desiredState) {
  const bootstrapModel = desiredState?.bootstrap_model;
  if (!bootstrapModel) {
    return "n/a";
  }
  if (bootstrapModel.materialization_mode === "reference" && bootstrapModel.local_path) {
    return bootstrapModel.local_path;
  }
  if (Array.isArray(bootstrapModel.source_urls) && bootstrapModel.source_urls.length > 1) {
    return `${desiredState?.inference?.model_cache_dir || desiredState?.inference?.gguf_cache_dir || "/naim/shared/models/cache"}/multipart`;
  }
  const targetFilename =
    bootstrapModel.target_filename ||
    bootstrapModel.local_path?.split("/").pop() ||
    bootstrapModel.source_url?.split("/").pop() ||
    "model.gguf";
  return `${desiredState?.inference?.gguf_cache_dir || "/naim/shared/models/gguf"}/${targetFilename}`;
}

export function bootstrapModelSourceLabel(bootstrapModel) {
  if (!bootstrapModel) {
    return "not configured";
  }
  if (bootstrapModel.materialization_mode === "reference" && bootstrapModel.local_path) {
    return `reference: ${bootstrapModel.local_path}`;
  }
  if (Array.isArray(bootstrapModel.source_urls) && bootstrapModel.source_urls.length > 0) {
    return `${bootstrapModel.source_urls.length} remote part${bootstrapModel.source_urls.length === 1 ? "" : "s"}`;
  }
  return bootstrapModel.local_path || bootstrapModel.source_url || "not configured";
}

export function isModelLibraryBaseGguf(item) {
  return (
    item?.format === "gguf" &&
    item?.kind === "file" &&
    normalizeModelLibraryItemQuantization(item?.quantization) === "base"
  );
}

export function isModelLibraryVllmModelDirectory(item) {
  return item?.format === "model-directory" && item?.kind === "directory";
}

export function modelLibraryQuantizationOptionsForItem(item) {
  if (isModelLibraryVllmModelDirectory(item)) {
    return [MODEL_LIBRARY_VLLM_FP8_SCALE_QUANTIZATION];
  }
  return MODEL_LIBRARY_GGUF_QUANTIZATIONS;
}

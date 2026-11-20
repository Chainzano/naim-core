import { inferModelFormat, inferModelQuantization } from "./formHelpers.js";

// Returns the plane form with a Model Library item as the plane model.
export function applyLibraryModelToForm(current, item) {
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
}

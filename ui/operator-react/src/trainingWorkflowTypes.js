export const workflowDataTypes = {
  model: { label: "Model", symbol: "◇", description: "Model weights and their configuration.", pattern: undefined },
  checkpoint: { label: "Training state", symbol: "↺", description: "Complete saved training state for native continuation.", pattern: "12 3 2 3" },
  dataset: { label: "Dataset", symbol: "▤", description: "A checked version of training or evaluation data.", pattern: undefined },
  features: { label: "Features", symbol: "▦", description: "Saved model representations reused during training.", pattern: "10 3" },
  parameters: { label: "Parameters", symbol: "ƒ", description: "Values that configure a training action.", pattern: "2 4" },
  study: { label: "Study", symbol: "⋈", description: "Saved parameter trials and their measured results.", pattern: "8 3 2 3" },
  report: { label: "Report", symbol: "✓", description: "Measurements from a check or evaluation.", pattern: "5 3" },
  artifact: { label: "Artifact", symbol: "□", description: "Checked files or a saved package.", pattern: undefined },
  control: { label: "Dependency", symbol: "↳", description: "Execution order without a data input.", pattern: "3 6" },
};

export const workflowBlockKinds = {
  data: { label: "Data", tone: "dataset", symbol: "▤" },
  model: { label: "Model", tone: "model", symbol: "◇" },
  features: { label: "Feature cache", tone: "features", symbol: "▦" },
  train: { label: "Training", tone: "training", symbol: "△" },
  validate: { label: "Validation", tone: "report", symbol: "✓" },
  search: { label: "Search", tone: "study", symbol: "⋈" },
  control: { label: "Control", tone: "control", symbol: "↳" },
  storage: { label: "Storage", tone: "artifact", symbol: "□" },
};

const nativeKinds = {
  model: "model", checkpoint: "model", place_model: "model",
  dataset: "data", prepare: "data", prepare_text: "data", sample: "data", mix: "data",
  verify: "validate", cache: "features", train: "train", calibrate: "validate",
  evaluate: "validate", device: "validate", compare: "validate", audit: "validate", model_report: "validate",
  condition: "control", select_model: "control", select_result: "control",
  artifact: "storage", publish: "storage", register_model: "storage", release_workspaces: "storage", cleanup_artifacts: "storage",
};

export const workflowOutputs = definition => definition?.outputs || [{ key: "output", type: definition?.output, label: "Output" }];
export const workflowTypeColor = type => `var(--wf-type-${type})`;
export const workflowPortType = port => port?.key === "after" ? "control" : Object.hasOwn(workflowDataTypes, port?.type) ? port.type : "artifact";

export function workflowBlockKind(definition) {
  if (Object.hasOwn(nativeKinds, definition?.type)) return nativeKinds[definition.type];
  const outputs = workflowOutputs(definition).map(port => port.type);
  if (outputs.includes("study") || outputs.includes("parameters")) return "search";
  if (definition?.category === "train") return "train";
  if (["verify", "evaluate"].includes(definition?.category)) return "validate";
  if (["publish", "export"].includes(definition?.category)) return "storage";
  if (outputs.includes("dataset")) return "data";
  if (outputs.includes("model")) return "model";
  if (outputs.includes("features")) return "features";
  if (outputs.includes("report")) return "validate";
  return "storage";
}

export function workflowConnectionType(edge, nodes, definitions) {
  if (edge.targetHandle === "after") return "control";
  const source = definitions.get(nodes.get(edge.source)?.type);
  return workflowPortType(workflowOutputs(source).find(port => port.key === (edge.sourceHandle || "output")));
}

export function workflowFieldType(field) {
  const type = Array.isArray(field.type) ? field.type.find(value => value !== "null") : field.type;
  if (["number", "integer", "number_list", "source_weights", "named_limits"].includes(type))
    return { tone: "parameters", label: type.includes("list") ? "Numbers" : type === "number" || type === "integer" ? "Number" : "Values" };
  if (type === "boolean") return { tone: "control", label: "On / off" };
  if (type === "select" || field.enum) return { tone: "study", label: "Choice" };
  if (["schema", "object"].includes(type)) return { tone: "study", label: "Settings" };
  if (["array", "string_list"].includes(type)) return { tone: "parameters", label: "List" };
  if (["node", "gpus"].includes(type)) return { tone: "features", label: type === "node" ? "Node" : "GPUs" };
  if (type === "feature_cache") return { tone: "features", label: "Features" };
  if (type === "checkpoint_job") return { tone: "model", label: "Checkpoint" };
  if (Object.hasOwn(workflowDataTypes, type)) return { tone: type, label: workflowDataTypes[type].label };
  return { tone: "artifact", label: "Text" };
}

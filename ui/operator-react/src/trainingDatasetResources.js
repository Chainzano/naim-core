// Resolve split choices through planned mixtures as well as existing versions.
export function workflowDatasetSplits(graph, actionId, datasets, definitions) {
  const visited = new Set();
  function visit(id) {
    if (!id || visited.has(id)) return [];
    visited.add(id);
    const node = graph.nodes.find(item => item.id === id);
    if (!node) return [];
    const dataset = datasets.find(item => item.id === node.settings?.job_id);
    if (dataset) return Object.keys(dataset.inspection?.splits || {});
    const definition = definitions.find(item => item.type === node.type);
    const ports = new Set((definition?.inputs || []).filter(port => port.type === "dataset").map(port => port.key));
    const sources = graph.edges.filter(edge => edge.target === id && ports.has(edge.targetHandle));
    if (!sources.length && definition?.output === "dataset") return ["train", "validation", "test"];
    return sources.flatMap(edge => visit(edge.source));
  }
  return [...new Set(visit(actionId))];
}

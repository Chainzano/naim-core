// GPU work requires reported devices; file actions can use storage-only nodes.
export function cudaTrainingNodes(nodes, observations) {
  const reported = new Set(observations.filter(item => item.gpu_telemetry?.devices?.length > 0).map(item => item.node_name));
  return nodes.filter(node => reported.has(node.value || node.node_name));
}

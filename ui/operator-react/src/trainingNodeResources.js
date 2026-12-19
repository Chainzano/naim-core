// GPU work requires reported devices; file actions can use storage-only nodes.
// `gpuNodes` are the node names with reported GPUs from the training resources.
export function cudaTrainingNodes(nodes, gpuNodes = []) {
  return nodes.filter(node => gpuNodes.includes(trainingNodeName(node)));
}

export function trainingNodeName(node) {
  return node.value || node.node_name;
}

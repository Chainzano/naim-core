import { sha256 } from "@noble/hashes/sha2.js";

export const GRAPH_PALETTE_VERSION = 1;
// OKLCH hues at 15-degree intervals, gamut-mapped to sRGB. The index is shared with native clients.
export const GRAPH_PALETTE = [
  "#ff8fb4",
  "#ff939d",
  "#ff9786",
  "#ff996a",
  "#f8a052",
  "#eba941",
  "#dab33a",
  "#c5bc42",
  "#acc455",
  "#8fcb6d",
  "#6fd087",
  "#49d3a1",
  "#0fd4bb",
  "#01d1d2",
  "#0acee6",
  "#29c9fa",
  "#65c1fe",
  "#85baff",
  "#9cb4ff",
  "#b0adff",
  "#c4a3ff",
  "#d99bf5",
  "#e995e2",
  "#f691cc",
];
export function categoryValue(value) {
  return typeof value === "string"
    ? value.normalize("NFC").replace(/^[\t-\r ]+|[\t-\r ]+$/g, "")
    : "";
}
export function categoryKey(node, mode = "type", selectedTag = "") {
  const kind = categoryValue(node.memory_kind || node.payload?.memory_kind);
  const type = categoryValue(node.type) || "unknown";
  const fallback = kind ? `kind:${kind}` : `type:${type}`;
  if (mode !== "tag") return fallback;
  const tags = [
    ...new Set(
      (Array.isArray(node.tags) ? node.tags : [])
        .map(categoryValue)
        .filter(Boolean),
    ),
  ].sort((a, b) => {
    const left = new TextEncoder().encode(a),
      right = new TextEncoder().encode(b);
    for (let i = 0; i < Math.min(left.length, right.length); i++)
      if (left[i] !== right[i]) return left[i] - right[i];
    return left.length - right.length;
  });
  const primary = categoryValue(node.primary_tag);
  const tag = tags.includes(selectedTag) ? selectedTag : primary || tags[0];
  return tag ? `tag:${tag}` : fallback;
}
export function categoryIndex(key) {
  const bytes = sha256(new TextEncoder().encode(key));
  return (
    ((bytes[0] * 0x1000000 + (bytes[1] << 16) + (bytes[2] << 8) + bytes[3]) >>>
      0) %
    24
  );
}
export function nodeRadius(degree) {
  return Math.min(24, 3 * Math.sqrt(1 + Math.max(0, Number(degree) || 0)));
}
export function graphNodeId(node) {
  return node.block_id || node.id || node.knowledge_id;
}
export function normalizeGraph(graph) {
  const nodes = [
    ...new Map(
      (graph?.nodes || [])
        .filter(graphNodeId)
        .map((node) => [graphNodeId(node), node]),
    ).values(),
  ].sort((a, b) => graphNodeId(a).localeCompare(graphNodeId(b)));
  const ids = new Set(nodes.map(graphNodeId));
  const edges = [
    ...new Map(
      (graph?.edges || []).map((edge) => {
        const source = edge.from_block_id || edge.source;
        const target = edge.to_block_id || edge.target;
        const id =
          edge.relation_id || edge.id || `${source}:${target}:${edge.type}`;
        return [id, { ...edge, id, source, target }];
      }),
    ).values(),
  ].filter((edge) => ids.has(edge.source) && ids.has(edge.target));
  const degree = new Map(nodes.map((node) => [graphNodeId(node), new Set()]));
  for (const edge of edges) {
    degree.get(edge.source).add(edge.id);
    degree.get(edge.target).add(edge.id);
  }
  return {
    ...graph,
    nodes: nodes.map((node) => ({
      ...node,
      id: graphNodeId(node),
      degree: node.degree ?? degree.get(graphNodeId(node)).size,
      degree_complete: node.degree_complete ?? false,
    })),
    edges,
  };
}
export function mergeGraph(previous, next) {
  if (previous.vault_id && next.vault_id && previous.vault_id !== next.vault_id)
    return normalizeGraph(next);
  return normalizeGraph({
    ...previous,
    ...next,
    partial: previous.partial || next.partial,
    nodes: [...(previous.nodes || []), ...(next.nodes || [])],
    edges: [...(previous.edges || []), ...(next.edges || [])],
  });
}
export function seedPosition(id) {
  const hash = sha256(new TextEncoder().encode(id));
  return {
    x: (hash[0] / 255 - 0.5) * 500,
    y: (hash[1] / 255 - 0.5) * 500,
    z: (hash[2] / 255 - 0.5) * 500,
  };
}

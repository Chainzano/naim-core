export const EDGE_STEPS = 12;

export function graphEdgePaths(edges) {
  const groups = new Map();
  for (const edge of [...edges].sort((a, b) => a.id.localeCompare(b.id))) {
    const key = JSON.stringify([edge.source, edge.target].sort());
    if (!groups.has(key)) groups.set(key, []);
    groups.get(key).push(edge);
  }
  return [...groups.values()].flatMap((group) =>
    group.map((edge, index) => ({
      ...edge,
      offset: (index - (group.length - 1) / 2) * 12,
      loopRadius: 14 + index * 5,
    })),
  );
}

export function edgePoint(edge, positions, progress) {
  const source = positions[edge.source],
    target = positions[edge.target];
  if (!source || !target) return null;
  if (edge.source === edge.target) {
    return {
      x: source.x + Math.sin(progress * Math.PI * 2) * edge.loopRadius,
      y: source.y + (1 - Math.cos(progress * Math.PI * 2)) * edge.loopRadius,
      z: source.z,
    };
  }
  const dx = target.x - source.x,
    dy = target.y - source.y;
  const length = Math.hypot(dx, dy);
  const sign = edge.source < edge.target ? 1 : -1;
  const shift = Math.sin(progress * Math.PI) * edge.offset * sign;
  return {
    x:
      source.x +
      (target.x - source.x) * progress +
      (length > 0.001 ? -dy / length : 1) * shift,
    y:
      source.y +
      (target.y - source.y) * progress +
      (length > 0.001 ? dx / length : 0) * shift,
    z: source.z + (target.z - source.z) * progress,
  };
}

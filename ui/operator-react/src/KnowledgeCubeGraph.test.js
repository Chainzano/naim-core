import { describe, expect, it } from "vitest";

import {
  buildLatticePositions,
  normalizeGraphNodes,
  selectLatticeNodePositions,
  selectSpatialLatticePositions,
} from "./KnowledgeCubeGraph.jsx";

describe("KnowledgeCubeGraph layout helpers", () => {
  it("builds a bounded cubic lattice with enough visible points", () => {
    const positions = buildLatticePositions(200);

    expect(positions.length).toBeGreaterThanOrEqual(200);
    expect(positions.length).toBeLessThanOrEqual(7 ** 3);
  });

  it("places a single active knowledge block near the lattice center", () => {
    const positions = buildLatticePositions(200);
    const [selected] = selectSpatialLatticePositions(positions, 1);

    expect(Math.abs(selected.x)).toBeLessThanOrEqual(0.4);
    expect(Math.abs(selected.y)).toBeLessThanOrEqual(0.4);
    expect(Math.abs(selected.z)).toBeLessThanOrEqual(0.4);
  });

  it("spreads active knowledge blocks across the lattice volume", () => {
    const positions = buildLatticePositions(200);
    const selected = selectSpatialLatticePositions(positions, 4);
    const xRange = Math.max(...selected.map((position) => position.x)) - Math.min(...selected.map((position) => position.x));
    const yRange = Math.max(...selected.map((position) => position.y)) - Math.min(...selected.map((position) => position.y));
    const zRange = Math.max(...selected.map((position) => position.z)) - Math.min(...selected.map((position) => position.z));

    expect(new Set(selected).size).toBe(4);
    expect(xRange).toBeGreaterThan(2);
    expect(yRange).toBeGreaterThan(2);
    expect(zRange).toBeGreaterThan(2);
  });

  it("keeps active block positions stable when graph nodes are reordered", () => {
    const positions = buildLatticePositions(200);
    const nodes = [
      { knowledge_id: "kv:b", title: "Beta" },
      { knowledge_id: "kv:a", title: "Alpha" },
      { knowledge_id: "kv:c", title: "Gamma" },
    ];
    const reorderedNodes = [nodes[2], nodes[0], nodes[1]];
    const selected = selectLatticeNodePositions(positions, nodes);
    const reorderedSelected = selectLatticeNodePositions(positions, reorderedNodes);

    const byId = new Map(nodes.map((node, index) => [node.knowledge_id, selected[index]]));
    reorderedNodes.forEach((node, index) => {
      expect(reorderedSelected[index]).toBe(byId.get(node.knowledge_id));
    });
  });

  it("deduplicates repeated graph nodes by their knowledge identity", () => {
    expect(
      normalizeGraphNodes([
        { knowledge_id: "kv:a", title: "Alpha" },
        { knowledge_id: "kv:a", title: "Alpha duplicate" },
        { block_id: "block:b", title: "Beta" },
      ]),
    ).toHaveLength(2);
  });
});

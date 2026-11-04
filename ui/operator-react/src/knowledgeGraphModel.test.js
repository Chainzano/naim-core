import { describe, it, expect } from "vitest";
import {
  categoryIndex,
  categoryKey,
  nodeRadius,
  normalizeGraph,
  mergeGraph,
  GRAPH_PALETTE,
} from "./knowledgeGraphModel.js";

describe("knowledge graph semantics", () => {
  it("uses the shared SHA-256 byte order and stable Unicode categories", () => {
    for (const [key, index] of [
      ["type:note", 23],
      ["type:knowledge_cell", 10],
      ["kind:working_fact", 23],
      ["tag:naim", 7],
      ["tag:знания", 15],
      ["tag:café", 18],
    ])
      expect(categoryIndex(key)).toBe(index);
    expect(
      categoryKey({ type: "note", tags: [" cafe\u0301 ", "naim"] }, "tag"),
    ).toBe("tag:café");
    expect(categoryKey({ type: "note", memory_kind: "working_fact" })).toBe(
      "kind:working_fact",
    );
    expect(categoryKey({ tags: [] }, "tag")).toBe("type:unknown");
    expect(GRAPH_PALETTE).toHaveLength(24);
  });
  it("keeps size independent from loaded hubs and caps the radius", () => {
    expect(nodeRadius(0)).toBe(3);
    expect(nodeRadius(3)).toBe(6);
    expect(nodeRadius(1e9)).toBe(24);
    expect(nodeRadius(-1)).toBe(3);
  });
  it("keeps historical blocks separate, removes dangling edges, and counts self-links once", () => {
    const graph = normalizeGraph({
      nodes: [
        { block_id: "a.v1", knowledge_id: "a" },
        { block_id: "a.v2", knowledge_id: "a" },
      ],
      edges: [
        { relation_id: "self", from_block_id: "a.v1", to_block_id: "a.v1" },
        { relation_id: "self", from_block_id: "a.v1", to_block_id: "a.v1" },
        { relation_id: "bad", from_block_id: "a.v1", to_block_id: "hidden" },
      ],
    });
    expect(graph.nodes).toHaveLength(2);
    expect(graph.nodes[0].degree).toBe(1);
    expect(graph.nodes[0].degree_complete).toBe(false);
    expect(graph.edges).toHaveLength(1);
    expect(
      mergeGraph(graph, {
        nodes: [{ block_id: "b", degree: 12, degree_complete: true }],
        edges: [],
      }).nodes,
    ).toHaveLength(3);
  });
});

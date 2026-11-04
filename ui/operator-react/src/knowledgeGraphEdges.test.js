import { describe, it, expect } from "vitest";
import { graphEdgePaths, edgePoint } from "./knowledgeGraphEdges.js";

describe("graph relation paths", () => {
  const positions = { a: { x: 0, y: 0, z: 0 }, b: { x: 100, y: 0, z: 0 } };
  it("keeps parallel and reverse relations distinct while preserving endpoints", () => {
    const paths = graphEdgePaths([
      { id: "one", source: "a", target: "b" },
      { id: "two", source: "b", target: "a" },
    ]);
    expect(edgePoint(paths[0], positions, 0)).toEqual(positions.a);
    expect(edgePoint(paths[1], positions, 0)).toEqual(positions.b);
    expect(edgePoint(paths[0], positions, 0.5).y).not.toEqual(
      edgePoint(paths[1], positions, 0.5).y,
    );
    expect(edgePoint(paths[1], positions, 1).x).toBe(0);
  });
  it("shows separate self loops and handles edges along the z axis", () => {
    const loops = graphEdgePaths([
      { id: "one", source: "a", target: "a" },
      { id: "two", source: "a", target: "a" },
    ]);
    expect(edgePoint(loops[0], positions, 0.5).y).toBeGreaterThan(0);
    expect(edgePoint(loops[0], positions, 0.5).y).not.toBe(
      edgePoint(loops[1], positions, 0.5).y,
    );
    expect(edgePoint(loops[0], positions, 1).y).toBeCloseTo(0);
    const path = graphEdgePaths([{ id: "one", source: "a", target: "b" }])[0];
    expect(
      edgePoint(path, { a: positions.a, b: { x: 0, y: 0, z: 100 } }, 0.5),
    ).toEqual({ x: 0, y: 0, z: 50 });
  });
});

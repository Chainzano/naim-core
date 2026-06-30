import { describe, expect, it } from "vitest";

import {
  buildLatticePositions,
  selectLatticeNodePositions,
} from "./KnowledgeCubeGraph.jsx";

describe("KnowledgeCubeGraph layout helpers", () => {
  it("builds a bounded cubic lattice with enough visible points", () => {
    const positions = buildLatticePositions(200);

    expect(positions.length).toBeGreaterThanOrEqual(200);
    expect(positions.length).toBeLessThanOrEqual(7 ** 3);
  });

  it("places a single active knowledge block near the lattice center", () => {
    const positions = buildLatticePositions(200);
    const [selected] = selectLatticeNodePositions(positions, 1);

    expect(selected).toBe(positions[Math.floor(positions.length / 2)]);
  });

  it("spreads active knowledge blocks across the lattice volume", () => {
    const positions = buildLatticePositions(200);
    const selected = selectLatticeNodePositions(positions, 4);
    const selectedIndexes = selected.map((position) => positions.indexOf(position));

    expect(new Set(selectedIndexes).size).toBe(4);
    expect(selectedIndexes[0]).toBe(0);
    expect(selectedIndexes[selectedIndexes.length - 1]).toBe(positions.length - 1);
    expect(selectedIndexes[1]).toBeGreaterThan(1);
  });
});

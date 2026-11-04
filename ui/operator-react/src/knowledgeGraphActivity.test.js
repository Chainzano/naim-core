import { describe, it, expect } from "vitest";
import { appendActivity, activityEffects } from "./knowledgeGraphActivity.js";

describe("retrieval activity", () => {
  const event = (sequence, extra = {}) => ({
    event_id: `s:${sequence}`,
    stream_id: "s",
    sequence,
    origin: "model_retrieval",
    type: "node.read",
    block_id: "a",
    ...extra,
  });
  it("deduplicates, sorts, bounds retained history, and resets it on restart", () => {
    expect(
      appendActivity([event(2)], [event(1), event(2)], "s").map(
        (item) => item.sequence,
      ),
    ).toEqual([1, 2]);
    expect(
      appendActivity(
        Array.from({ length: 3000 }, (_, index) => event(index)),
        [],
        "s",
      ),
    ).toHaveLength(2048);
    expect(
      appendActivity([event(1)], [event(1, { stream_id: "new" })], "new"),
    ).toHaveLength(1);
  });
  it("only animates recorded model reads and traversals with loaded endpoints", () => {
    const output = activityEffects(
      [
        event(1),
        event(2, { origin: "ui" }),
        event(3, { block_id: "unloaded" }),
        event(4, {
          type: "edge.traversed",
          from_block_id: "b",
          to_block_id: "a",
        }),
        event(5, { type: "context.included" }),
      ],
      new Set(["a", "b"]),
    );
    expect(output.effects.map((item) => item.kind)).toEqual([
      "node",
      "edge",
      "included",
    ]);
    expect(output.effects[1]).toMatchObject({ source: "b", target: "a" });
    expect(output.unloaded).toBe(1);
    expect(
      activityEffects(
        Array.from({ length: 300 }, (_, index) => event(index)),
        new Set(["a"]),
      ),
    ).toMatchObject({ aggregated: 44 });
  });
  it("does not animate a traversal when its relation is not loaded", () => {
    const output = activityEffects(
      [
        event(1, {
          type: "edge.traversed",
          relation_id: "missing",
          from_block_id: "a",
          to_block_id: "b",
        }),
      ],
      new Set(["a", "b"]),
      new Set(["other"]),
    );
    expect(output).toMatchObject({ effects: [], unloaded: 1 });
  });
});

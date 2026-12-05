import { describe, expect, it } from "vitest";
import { interactionReasonMessage, planeLinksFromDesiredState } from "./planeView.js";

function replicaState() {
  return {
    instances: [
      {
        name: "infer-alpha",
        role: "infer",
        node_name: "node-a",
        environment: {
          NAIM_REPLICA_UPSTREAMS: "http://infer-alpha-replica-0:8000,http://infer-alpha-replica-1:8000",
        },
      },
      { name: "infer-alpha-replica-0", role: "infer", node_name: "node-a", environment: {} },
      { name: "infer-alpha-replica-1", role: "infer", node_name: "node-b", environment: {} },
      { name: "worker-alpha-0", role: "worker", node_name: "node-a" },
    ],
  };
}

describe("plane links", () => {
  it("lists only the replicas on other nodes", () => {
    const links = planeLinksFromDesiredState(replicaState(), [
      { node_name: "node-a", link_address: "10.102.0.1" },
      { node_name: "node-b", link_address: "10.102.0.2" },
    ]);
    expect(links).toEqual([
      {
        name: "infer-alpha-replica-1",
        fromNode: "node-a",
        toNode: "node-b",
        port: 8000,
        linkAddress: "10.102.0.2",
      },
    ]);
  });

  it("shows an empty link address when the replica node has none", () => {
    const links = planeLinksFromDesiredState(replicaState(), [{ node_name: "node-b", link_address: null }]);
    expect(links).toHaveLength(1);
    expect(links[0].linkAddress).toBe("");
  });

  it("returns no links without replicas", () => {
    expect(planeLinksFromDesiredState(null)).toEqual([]);
    expect(planeLinksFromDesiredState({ instances: [{ name: "infer", role: "infer", environment: {} }] })).toEqual([]);
  });
});

describe("interaction reasons", () => {
  it("shows the GPU memory check text", () => {
    const detail =
      "not enough GPU memory for the model on node buildhost: GPU 2 needs 22135 MiB, the plane share is 20000 MiB, short 2135 MiB";
    expect(interactionReasonMessage({ reason: "gpu_memory_insufficient", failure_detail: detail })).toBe(detail);
    expect(interactionReasonMessage({ reason: "gpu_memory_insufficient" })).toMatch(/GPU memory/);
  });

  it("explains replica readiness", () => {
    expect(interactionReasonMessage({ reason: "no_ready_replicas" })).toBe("No model replica is ready yet.");
    expect(interactionReasonMessage({ reason: "replica_group_partial" })).toBe("Not all model replicas are ready yet.");
  });
});

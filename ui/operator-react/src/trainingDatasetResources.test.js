import { expect, it } from "vitest";
import { workflowDatasetSplits } from "./trainingDatasetResources.js";
it("retains special test splits through new mixtures and compute input checks", () => {
  const definitions = [
    { type: "dataset", output: "dataset", inputs: [] },
    { type: "prepare", output: "dataset", inputs: [] },
    { type: "mix", output: "dataset", inputs: [{ key: "source_a", type: "dataset" }, { key: "source_b", type: "dataset" }] },
    { type: "verify", output: "dataset", inputs: [{ key: "dataset", type: "dataset" }] },
    { type: "evaluate", output: "report", inputs: [{ key: "dataset", type: "dataset" }] },
  ];
  const graph = { nodes: [{ id: "old", type: "dataset", settings: { job_id: "version" } }, { id: "new", type: "prepare" }, { id: "mix", type: "mix" }, { id: "inputs", type: "verify" }, { id: "test", type: "evaluate" }], edges: [
    { source: "old", target: "mix", targetHandle: "source_a" }, { source: "new", target: "mix", targetHandle: "source_b" },
    { source: "mix", target: "inputs", targetHandle: "dataset" }, { source: "inputs", target: "test", targetHandle: "dataset" },
  ] };
  const datasets = [{ id: "version", inspection: { splits: { train: {}, validation: {}, test: {}, "accented-test": {} } } }];
  expect(workflowDatasetSplits(graph, "test", datasets, definitions)).toEqual(["train", "validation", "test", "accented-test"]);
  graph.edges.push({ source: "test", target: "inputs", targetHandle: "dataset" });
  expect(workflowDatasetSplits(graph, "test", datasets, definitions)).toContain("accented-test");
});

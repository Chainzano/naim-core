import React from "react";
import { renderToStaticMarkup } from "react-dom/server";
import { expect, it } from "vitest";
import { WorkflowResults } from "./TrainingWorkflow.jsx";

it("shows a quality goal once when publication retains the model report", () => {
  const report = { goal: { passed: false, actual: 10, target: 20 }, evaluation: { subsets: { difficult: { wer: .2 } } } };
  const run = { status: "completed", graph: { nodes: [{ id: "cal", type: "calibrate" }, { id: "choose", type: "select_model" }, { id: "save", type: "publish" }] },
    stages: [{ key: "cal", label: "Measured calibration", result: { evaluation: report.evaluation } },
      { key: "choose", label: "Final choice", result: report },
      { key: "save", label: "Save output", result: { ...report, library_run_id: "run", library_name: "Saved reader",
        acceptance: { status: "experimental", reasons: ["The declared quality goal was not met."] } } }] };
  const output = renderToStaticMarkup(<WorkflowResults run={run} />);
  expect(output).toContain("One or more acceptance checks did not pass.");
  expect(output.match(/Final choice/g)).toHaveLength(1);
  expect(output).not.toContain("Save output:");
  expect(output.match(/20.00%/g)).toHaveLength(1);
  expect(output).toContain("Experimental model");
  expect(output).toContain("Excluded from automatic model selection");
});

it("shows file-only outputs without an empty speech quality table", () => {
  const run = { status:"completed", stages:[{key:"restore",label:"Restore dataset",result:{outputs:{output:{
    kind:"dataset",format:"naim-speech-dataset-v1",sha256:"version-a",file_count:12,size_bytes:2097152,
    splits:{train:8,validation:2,test:2},storage_publication:{node_name:"store01",status:"verified"},
  }}}}] };
  const output = renderToStaticMarkup(<WorkflowResults run={run} />);
  expect(output).toContain("Restore dataset · output");
  expect(output).toContain("store01 · verified");
  expect(output).toContain("train records");
  expect(output).toContain("2 MiB");
  expect(output).not.toContain("<table");
});

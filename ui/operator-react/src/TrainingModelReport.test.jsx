import React from "react";
import { renderToStaticMarkup } from "react-dom/server";
import { expect, test } from "vitest";
import TrainingModelReport from "./TrainingModelReport.jsx";
import { workflowOutputsWithResults } from "./TrainingArtifactResults.jsx";

test("keeps memory and speed measurements attached to their device and split", () => {
  const report = { format:"naim-model-report-v1", model:{ name:"Saved speech reader" },
    package:{ size_bytes:1677076694, quantization:"none" }, measurements:[{
      node_name:"buildhost", split:"test", hardware:{ gpu_name:"RTX PRO 6000", architecture:"x86_64" },
      process_peak_rss_bytes:2147483648, precision:{ float16:200, float32:100 },
      evaluation:{ peak_allocated_mib:2048, peak_reserved_mib:4096,
        languages:{ en:{ clips:647, wer:.17, cer:.09, real_time_factor:.004, latency_p95_seconds:.025 } } },
    }, { node_name:"other-node", split:"accented-test", hardware:{ gpu_name:"Other GPU" }, evaluation:{} }],
    memory_scope:"Observed memory, not a minimum requirement." };
  const html = renderToStaticMarkup(<TrainingModelReport report={report} />);
  expect(html).toContain("Not quantized");
  expect(html).toContain("float16, float32");
  expect(html).toContain("250× real time");
  expect(html).toContain("25 ms");
  expect(html).toContain("buildhost · test");
  expect(html).toContain("other-node · accented-test");
  expect(html).toContain("Observed memory, not a minimum requirement.");
  expect(html).toContain("Not reported");
});

test("retains native report blocks in workflow results without inventing zero measurements", () => {
  const report = { format:"naim-model-report-v1", package:{ size_bytes:null, quantization:null }, measurements:[] };
  const outputs = workflowOutputsWithResults({ stages:[{ key:"report", result:report }] });
  expect(outputs).toHaveLength(1);
  expect(outputs[0].value).toBe(report);
  const html = renderToStaticMarkup(<TrainingModelReport report={report} />);
  expect(html).toContain("Not reported");
  expect(html).not.toContain("0 GiB");
  expect(html).not.toContain("Not quantized");
});

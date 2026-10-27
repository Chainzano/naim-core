import React from "react";
import { renderToStaticMarkup } from "react-dom/server";
import { describe, expect, it } from "vitest";
import { RunActivity, RunProgress } from "./TrainingWorkspace.jsx";

describe("artifact publication progress", () => {
  const job = { status: "running", phase: "publishing", training_config: {}, assignment_progress: {
    phase: "publishing", files_done: 3, files_total: 4, bytes_done: 3072, bytes_total: 4096,
    reused_payload_files: 2, transfer_bytes_per_second: 5 * 1024 ** 2, active_batches: 1, ts: 1792660000,
  } };
  it("shows checked publication progress independently of training steps", () => {
    const html = renderToStaticMarkup(<RunProgress job={job} metrics={[]} />);
    expect(html).toContain("75.0% of output files saved and checked");
    expect(html).toContain('value="75"');
    const activity = renderToStaticMarkup(<RunActivity job={job} metrics={[]} events={[]} logs={[]} />);
    for (const text of ["Files saved and checked", "Reused files", "5.0 MiB/s", "Active batches", "Saving checked results to storage"])
      expect(activity).toContain(text);
  });
  it("uses file counts for zero-byte payloads and does not invent missing totals", () => {
    const empty = { ...job, assignment_progress: { phase: "publishing", files_done: 1, files_total: 2, bytes_total: 0 } };
    expect(renderToStaticMarkup(<RunProgress job={empty} metrics={[]} />)).toContain("50.0% of output files saved and checked");
    expect(renderToStaticMarkup(<RunProgress job={{ ...empty, assignment_progress: { phase: "publishing" } }} metrics={[]} />)).toContain("Work total not reported");
  });
  it("shows preparation without counting it against the training time limit", () => {
    const preparing = { status: "running", phase: "starting", created_at: "2026-10-27 06:00:00",
      training_config: { max_runtime_seconds: 36000 } };
    const html = renderToStaticMarkup(<RunProgress job={preparing} metrics={[]} />);
    expect(html).toContain("Preparing checked inputs");
    expect(html).toContain("Action wall time");
    expect(html).toContain("Executor time");
    expect(html).not.toContain("of the time limit");
    expect(html).not.toContain('value="0"');
  });
});

import { describe, expect, it } from "vitest";
import { trainingPreparation } from "./trainingPreparation.js";

describe("training preparation state", () => {
  const job = { status: "running", phase: "starting", created_at: "2026-10-27 06:00:00" };
  it("reports real wall time without inventing an executor measurement", () => {
    const value = trainingPreparation(job, [], [], Date.parse("2026-10-27T06:35:00Z"));
    expect(value.title).toBe("Preparing checked inputs");
    expect(value.elapsed).toBe(2100);
    expect(value.filesTotal).toBeUndefined();
  });
  it("uses fresh file verification measurements", () => {
    const value = trainingPreparation(job,
      [{ ts: 20, verification_file: "audio.wav", verification_file_bytes: 512, verification_file_total_bytes: 1024 }],
      [{ ts: 19, phase: "verifying-inputs", file: "previous.wav" }]);
    expect(value.title).toBe("Checking input files");
    expect(value.file).toBe("audio.wav");
    expect(value.bytesDone).toBe(512);
    expect(value.bytesTotal).toBe(1024);
  });
  it("does not keep stale preparation after compute or publication starts", () => {
    const events = [{ ts: 10, phase: "verifying-inputs" }];
    for (const metrics of [[{ ts: 20, step: 1 }], [{ ts: 20, processed_rows: 100 }],
      [{ ts: 20, rows_done: 100 }, { ts: 21, elapsed_seconds: 10 }]])
      expect(trainingPreparation(job, metrics, events)).toBeNull();
    expect(trainingPreparation(job, [], [...events, { ts: 20, phase: "training" }])).toBeNull();
    expect(trainingPreparation({ ...job, phase: "publishing", assignment_progress: { phase: "publishing" } }, [], events)).toBeNull();
    expect(trainingPreparation({ ...job, status: "completed" }, [], events)).toBeNull();
  });
  it("does not show a previous file while loading the model", () => {
    const value = trainingPreparation(job, [{ ts: 10, verification_file: "old.bin" }],
      [{ ts: 20, phase: "loading-model" }]);
    expect(value.file).toBeUndefined();
  });
});

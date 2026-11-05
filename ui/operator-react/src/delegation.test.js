import { describe, expect, it } from "vitest";

import {
  delegationPhaseLabel,
  delegationPollMs,
  delegationTaskBadge,
  delegationTaskTitle,
  hasActiveDelegationTasks,
  shortPeerLabel,
} from "./delegation.js";

const FINGERPRINT = "9f2c1ab3d4e56789abcdef0123456789abcdef0123456789abcdef01";

describe("delegation journal utils", () => {
  it("marks remote executors with the approved peer label", () => {
    const badge = delegationTaskBadge({
      id: "task-1",
      peer: FINGERPRINT,
      peer_label: "10.0.0.5:8181",
      phase: "running",
    });
    expect(badge.label).toBe("delegated → 10.0.0.5:8181");
    expect(badge.className).toBe("delegation-badge is-delegated is-active");
  });

  it("falls back to the shortened fingerprint without a peer label", () => {
    const badge = delegationTaskBadge({
      id: "task-2",
      peer: FINGERPRINT,
      peer_label: "",
      phase: "reserved",
    });
    expect(badge.label).toBe("delegated → 9f2c1ab3d4e5…");
    expect(badge.className).toContain("is-delegated");
    expect(badge.className).toContain("is-active");
  });

  it("marks locally executed tasks as local", () => {
    const badge = delegationTaskBadge({
      id: "task-3",
      peer: "local",
      peer_label: "local",
      phase: "completed",
    });
    expect(badge.label).toBe("local");
    expect(badge.className).toBe("delegation-badge is-local");
  });

  it("marks undispatched tasks as pending executor", () => {
    const badge = delegationTaskBadge({
      id: "task-4",
      peer: "",
      peer_label: "",
      phase: "dispatching",
    });
    expect(badge.label).toBe("pending executor");
    expect(badge.className).toBe("delegation-badge is-pending is-active");
  });

  it("stops pulsing terminal tasks", () => {
    for (const phase of ["completed", "failed", "cancelled", "interrupted"]) {
      const badge = delegationTaskBadge({
        id: "task-5",
        peer: FINGERPRINT,
        peer_label: "10.0.0.5:8181",
        phase,
      });
      expect(badge.className).not.toContain("is-active");
    }
  });

  it("tolerates malformed rows", () => {
    expect(delegationTaskBadge(null).label).toBe("unknown");
    expect(delegationTaskBadge({}).label).toBe("pending executor");
    expect(delegationTaskTitle(null)).toBe("task");
    expect(delegationTaskTitle({ id: "t-1" })).toBe("t-1");
  });

  it("labels phases with human-readable text", () => {
    expect(delegationPhaseLabel("running")).toBe("Running");
    expect(delegationPhaseLabel("cancelled")).toBe("Cancelled");
    expect(delegationPhaseLabel("weird-phase")).toBe("weird-phase");
    expect(delegationPhaseLabel(undefined)).toBe("Unknown");
  });

  it("shortens fingerprints for display", () => {
    expect(shortPeerLabel(FINGERPRINT)).toBe("9f2c1ab3d4e5…");
    expect(shortPeerLabel("abc")).toBe("abc");
    expect(shortPeerLabel("")).toBe("unknown peer");
  });

  it("detects in-flight tasks for fast polling", () => {
    expect(hasActiveDelegationTasks([])).toBe(false);
    expect(hasActiveDelegationTasks(null)).toBe(false);
    expect(
      hasActiveDelegationTasks([{ phase: "completed" }, { phase: "failed" }]),
    ).toBe(false);
    expect(
      hasActiveDelegationTasks([{ phase: "completed" }, { phase: "running" }]),
    ).toBe(true);
    expect(
      hasActiveDelegationTasks([{ phase: "dispatching" }, { phase: "uncertain" }]),
    ).toBe(true);
  });

  it("polls fast while tasks are in flight and slow when idle", () => {
    expect(delegationPollMs([])).toBe(30000);
    expect(delegationPollMs(null)).toBe(30000);
    expect(delegationPollMs([{ phase: "running" }])).toBe(5000);
    expect(delegationPollMs([{ phase: "dispatching" }])).toBe(5000);
    expect(delegationPollMs([{ phase: "completed" }])).toBe(30000);
  });
});
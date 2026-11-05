// Pure helpers for delegated-task journal labels and badges.
//
// The controller reports the owner's task journal through one endpoint:
//   * GET /api/v1/delegation/tasks returns
//       {tasks: [{id, operation, peer, peer_label, phase, updated,
//                 cancelled, delegated}]}
//     where `peer` is "local" for tasks executed by this controller, an
//     approved controller fingerprint for delegated tasks, and "" while the
//     task is still waiting for an executor. `peer_label` is the approved
//     peer's endpoint host (or an empty string when unresolvable) and
//     `delegated` is true exactly for remote executors.
//   * a 404 means the controller was built without NAIM_FEATURE_DELEGATION —
//     the UI hides the panel and re-probes at most once a day.
//
// No React and no fetch here — everything is unit-testable with vitest.

export const DELEGATION_TASKS_PATH = "/api/v1/delegation/tasks";
export const DELEGATION_DISABLED_REPROBE_MS = 24 * 60 * 60 * 1000;

const ACTIVE_PHASES = new Set([
  "dispatching",
  "uncertain",
  "reserved",
  "running",
]);

const PHASE_LABELS = {
  dispatching: "Dispatching",
  uncertain: "Uncertain",
  reserved: "Reserved",
  running: "Running",
  completed: "Completed",
  failed: "Failed",
  cancelled: "Cancelled",
  interrupted: "Interrupted",
  stopped: "Stopped",
};

// True while a task can still change state (the panel keeps fast polling).
export function hasActiveDelegationTasks(tasks) {
  if (!Array.isArray(tasks)) {
    return false;
  }
  return tasks.some((task) => task && ACTIVE_PHASES.has(task.phase));
}

// Human-readable label for a journal phase (unknown phases display raw).
export function delegationPhaseLabel(phase) {
  if (typeof phase === "string" && phase && PHASE_LABELS[phase]) {
    return PHASE_LABELS[phase];
  }
  return typeof phase === "string" && phase ? phase : "Unknown";
}

// Short display for a peer fingerprint ("9f2c1ab3d4e5…").
export function shortPeerLabel(fingerprint) {
  if (typeof fingerprint !== "string" || fingerprint.length === 0) {
    return "unknown peer";
  }
  if (fingerprint.length <= 12) {
    return fingerprint;
  }
  return fingerprint.slice(0, 12) + "\u2026";
}

// Badge for a journal row. Returns {label, className}:
//   * remote executor -> "delegated → <peer label>" (blue, pulses while active)
//   * local executor  -> "local"
//   * not dispatched  -> "pending executor" (dashed)
export function delegationTaskBadge(task, nowMs = Date.now()) {
  if (!task || typeof task !== "object") {
    return { label: "unknown", className: "delegation-badge" };
  }
  const active = ACTIVE_PHASES.has(task.phase) ? " is-active" : "";
  if (task.peer === "local") {
    return { label: "local", className: "delegation-badge is-local" + active };
  }
  if (!task.peer) {
    return {
      label: "pending executor",
      className: "delegation-badge is-pending" + active,
    };
  }
  const target =
    typeof task.peer_label === "string" && task.peer_label
      ? task.peer_label
      : shortPeerLabel(task.peer);
  return {
    label: "delegated \u2192 " + target,
    className: "delegation-badge is-delegated" + active,
  };
}

// Bounded task id for row display ("task-1234\u2026" style is not needed —
// journal ids are already short bounded identifiers).
export function delegationTaskTitle(task) {
  if (!task || typeof task.id !== "string" || !task.id) {
    return "task";
  }
  return task.id;
}

// Poll interval for the journal: fast while anything is in flight, slow
// otherwise. Returns null when the feature is disabled (no polling).
export function delegationPollMs(tasks, nowMs = Date.now()) {
  if (typeof nowMs !== "number" || !Number.isFinite(nowMs)) {
    return 30000;
  }
  return hasActiveDelegationTasks(tasks) ? 5000 : 30000;
}
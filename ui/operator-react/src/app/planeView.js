import { CHAT_LANGUAGE_OPTIONS } from "./constants.js";
import { compactBytes } from "./format.js";

// Binding of a Skills Factory skill to one plane.
export function buildEmptySkillBindingForm() {
  return {
    id: "",
    enabled: true,
    sessionIdsText: "",
    naimLinksText: "",
    allowedEffects: ["read"],
  };
}

// Program effects that a plane binding can allow. Context operations on the
// device (files, devices, UI) are approved by the client itself.
export const PROGRAM_BINDING_EFFECTS = [
  { value: "read", label: "Read", detail: "Knowledge Vault and client files" },
  { value: "write", label: "Write", detail: "Changes data" },
  { value: "network", label: "Network", detail: "Web pages through WebGateway" },
  { value: "device", label: "Device", detail: "Device commands and app actions" },
];

export function normalizeAllowedEffects(value) {
  const allowed = new Set(Array.isArray(value) ? value : ["read"]);
  return PROGRAM_BINDING_EFFECTS.map((effect) => effect.value).filter((effect) => allowed.has(effect));
}

export function normalizeChatLanguage(value) {
  const normalized = String(value || "").trim().toLowerCase();
  return CHAT_LANGUAGE_OPTIONS.some((option) => option.value === normalized)
    ? normalized
    : "";
}

export function supportedChatLanguageOptions(desiredState, interactionStatus) {
  const allowed = Array.isArray(desiredState?.interaction?.supported_response_languages) &&
    desiredState.interaction.supported_response_languages.length > 0
    ? desiredState.interaction.supported_response_languages
    : Array.isArray(interactionStatus?.supported_response_languages) &&
        interactionStatus.supported_response_languages.length > 0
      ? interactionStatus.supported_response_languages
      : CHAT_LANGUAGE_OPTIONS.map((option) => option.value);
  const allowedSet = new Set(allowed.map((item) => normalizeChatLanguage(item)).filter(Boolean));
  return CHAT_LANGUAGE_OPTIONS.filter((option) => allowedSet.has(option.value));
}

export function eventSeverityClass(severity) {
  if (severity === "error") {
    return "is-critical";
  }
  if (severity === "warning") {
    return "is-warning";
  }
  return "is-healthy";
}

export function alertSeverityClass(severity) {
  if (severity === "critical") {
    return "is-critical";
  }
  if (severity === "warning") {
    return "is-warning";
  }
  if (severity === "booting") {
    return "is-booting";
  }
  return "is-healthy";
}

export function runtimeIndicatorClass(value, fallbackHealth) {
  if (value === true) {
    return "is-healthy";
  }
  if (value === false) {
    return "is-warning";
  }
  if (fallbackHealth === "stale" || fallbackHealth === "failed") {
    return "is-critical";
  }
  return "is-booting";
}

export function planeStateClass(state) {
  if (state === "failed" || state === "degraded") {
    return "is-critical";
  }
  if (state === "stopping" || state === "starting" || state === "stopped") {
    return "is-warning";
  }
  return "is-healthy";
}

export function planeDisplayState(plane) {
  if (!plane) {
    return "unknown";
  }
  if ((plane.failed_assignments ?? 0) > 0) {
    return "failed bootstrap";
  }
  if (plane.staged_update) {
    return "staged update";
  }
  return plane.state || "unknown";
}

export function planeDisplayStateClass(plane) {
  const label = planeDisplayState(plane);
  if (label === "failed bootstrap") {
    return "is-critical";
  }
  if (label === "staged update") {
    return "is-warning";
  }
  return planeStateClass(label);
}

export function interactionReasonMessage(status) {
  const reason = status?.reason || "";
  const failureDetail = status?.failure_detail || "";
  if (reason === "plane_mode_compute") {
    return "Interaction is disabled for compute planes.";
  }
  if (reason === "plane_not_running") {
    return "Start the plane to enable chat interaction.";
  }
  if (reason === "unsupported_local_runtime") {
    return failureDetail || "This plane cannot be materialized on the local host.";
  }
  if (reason === "no_observation") {
    return "Waiting for a fresh infer-node observation.";
  }
  if (reason === "runtime_start_failed") {
    return failureDetail || "Runtime startup failed on the infer node.";
  }
  if (reason === "turboquant_unsupported") {
    return failureDetail || "TurboQuant is enabled but the configured llama.cpp runtime does not support the requested cache types.";
  }
  if (reason === "gpu_memory_insufficient") {
    return failureDetail || "The model does not fit in the free GPU memory or in the plane share of its GPUs.";
  }
  if (reason === "no_ready_replicas") {
    return "No model replica is ready yet.";
  }
  if (reason === "replica_group_partial" || reason === "replica_group_missing" || reason === "worker_group_partial") {
    return "Not all model replicas are ready yet.";
  }
  if (reason === "runtime_status_missing") {
    return "Runtime status is not available yet.";
  }
  if (reason === "active_model_missing") {
    return "No active model is loaded yet.";
  }
  if (reason === "gateway_not_ready") {
    return "Gateway is not ready yet.";
  }
  if (reason === "inference_not_ready") {
    return "Inference runtime is not ready yet.";
  }
  if (reason === "gateway_target_missing") {
    return "Controller could not resolve an interaction target.";
  }
  return "Interaction is available when the LLM plane is running and launch-ready.";
}

// The plane links of a llama.cpp plane: one for each replica that is not on the
// node of the gateway infer (see PlaneLinkSpec in naim-node). The gateway calls
// such a replica through link-out on its node and link-in on the replica node.
export function planeLinksFromDesiredState(desiredState, hostdHosts = []) {
  const instances = Array.isArray(desiredState?.instances) ? desiredState.instances : [];
  const gateway = instances.find(
    (instance) => instance?.role === "infer" && instance?.environment?.NAIM_REPLICA_UPSTREAMS,
  );
  if (!gateway) {
    return [];
  }
  const linkAddresses = new Map(
    (Array.isArray(hostdHosts) ? hostdHosts : []).map((host) => [host?.node_name, host?.link_address || ""]),
  );
  return String(gateway.environment.NAIM_REPLICA_UPSTREAMS)
    .split(",")
    .map((url) => url.trim().replace(/^[a-z]+:\/\//, ""))
    .map((authority) => {
      const colon = authority.lastIndexOf(":");
      const name = colon > 0 ? authority.slice(0, colon) : authority;
      const replica = instances.find((instance) => instance?.name === name);
      if (!replica || !replica.node_name || replica.node_name === gateway.node_name) {
        return null;
      }
      return {
        name,
        fromNode: gateway.node_name || "",
        toNode: replica.node_name,
        port: colon > 0 ? Number(authority.slice(colon + 1)) : null,
        linkAddress: linkAddresses.get(replica.node_name) || "",
      };
    })
    .filter(Boolean);
}

export function browsingIndicatorCompact(browsing) {
  return browsing?.indicator?.compact || "";
}

export function browsingTraceCompact(browsing) {
  if (!Array.isArray(browsing?.trace) || browsing.trace.length === 0) {
    return "";
  }
  return browsing.trace
    .map((item) => item?.compact || "")
    .filter(Boolean)
    .join(" · ");
}

export function selectedKnowledgeIdsFromDesiredState(desiredState) {
  return Array.isArray(desiredState?.knowledge?.selected_knowledge_ids)
    ? desiredState.knowledge.selected_knowledge_ids.filter((item) => typeof item === "string" && item.trim())
    : [];
}

export function knowledgeContextPolicyFromDesiredState(desiredState) {
  return desiredState?.knowledge?.context_policy || {};
}

export function compactSkillList(items) {
  const skills = Array.isArray(items) ? items : [];
  return skills
    .map((item) => item?.name || item?.id || item?.skill_id || "")
    .filter(Boolean)
    .slice(0, 4)
    .join(", ");
}

export function buildChatEnrichmentMeta(payload = {}, session = {}, previous = null) {
  const appliedSkills = payload.applied_skills || session.applied_skills || previous?.appliedSkills || [];
  const knowledge =
    payload.knowledge ||
    payload.knowledge_context ||
    session.knowledge ||
    session.knowledge_context ||
    previous?.knowledge ||
    null;
  const compression =
    payload.compression ||
    payload.compression_state ||
    session.compression ||
    session.compression_state ||
    previous?.compression ||
    null;
  const hasPayload =
    (Array.isArray(appliedSkills) && appliedSkills.length > 0) ||
    Boolean(knowledge) ||
    Boolean(compression);
  return hasPayload
    ? {
        appliedSkills,
        knowledge,
        compression,
      }
    : previous;
}

export function observedStateForObservation(observation) {
  return observation?.observed_state || {};
}

export function observedInstancesForObservation(observation) {
  const state = observedStateForObservation(observation);
  return Array.isArray(state.instances) ? state.instances : [];
}

export function instanceRole(instance) {
  const subrole =
    instance?.labels?.["naim.subrole"] ||
    instance?.environment?.NAIM_INSTANCE_SUBROLE ||
    "";
  if (subrole === "aggregator") {
    return "aggregator";
  }
  const upstreams = instance?.environment?.NAIM_REPLICA_UPSTREAMS || "";
  if ((instance?.kind === "infer" || instance?.role === "infer") && upstreams) {
    return "aggregator";
  }
  return instance?.kind || instance?.role || "instance";
}

export function instanceSortWeight(instance) {
  const role = instanceRole(instance);
  if (role === "app") {
    return 0;
  }
  if (role === "aggregator") {
    return 1;
  }
  if (role === "infer") {
    return 2;
  }
  if (role === "worker") {
    return 3;
  }
  return 4;
}

export function sortInstances(instances) {
  return [...(instances || [])].sort((left, right) => {
    const weightDiff = instanceSortWeight(left) - instanceSortWeight(right);
    if (weightDiff !== 0) {
      return weightDiff;
    }
    return String(left?.name || "").localeCompare(String(right?.name || ""));
  });
}

export function deriveObservedRuntime(observationItems, nodeItems) {
  const observedInstances = [];
  const nodeRuntime = new Map();

  for (const observation of observationItems) {
    const instances = observedInstancesForObservation(observation);
    const hasObservedRuntime =
      observation?.runtime_status?.available === true ||
      observation?.instance_runtimes?.available === true ||
      observation?.applied_generation !== null && observation?.applied_generation !== undefined ||
      instances.length > 0;
    const isHealthyNode =
      observation?.status !== "stale" &&
      observation?.status !== "failed" &&
      observation?.status !== "error";
    const runtimeLaunchReady = hasObservedRuntime ? isHealthyNode : false;
    const runtimePhase = observation?.runtime_status?.snapshot?.phase || (hasObservedRuntime ? "applied" : "pending");
    observedInstances.push(...instances);
    nodeRuntime.set(observation.node_name, {
      runtimeLaunchReady,
      runtimePhase,
      observedInstanceCount: instances.length,
      appliedGeneration: observation?.applied_generation,
      observationStatus: observation?.status || "unknown",
    });
  }

  let readyNodes = 0;
  let notReadyNodes = 0;
  for (const node of nodeItems) {
    const derived = nodeRuntime.get(node.node_name);
    const ready =
      node.runtime_launch_ready === true ||
      (node.runtime_launch_ready === null || node.runtime_launch_ready === undefined
        ? derived?.runtimeLaunchReady === true
        : false);
    if (ready) {
      readyNodes += 1;
    } else {
      notReadyNodes += 1;
    }
  }

  return {
    observedInstances: sortInstances(observedInstances),
    readyNodes,
    notReadyNodes,
    nodeRuntime,
  };
}

export function formatInstanceRoleSummary(instances) {
  const roleCounts = new Map();
  for (const instance of instances || []) {
    const role = instanceRole(instance);
    roleCounts.set(role, (roleCounts.get(role) || 0) + 1);
  }

  const preferredOrder = ["app", "aggregator", "infer", "worker"];
  const parts = [];

  for (const role of preferredOrder) {
    const count = roleCounts.get(role) || 0;
    if (count > 0) {
      parts.push(`${count} ${role}`);
      roleCounts.delete(role);
    }
  }

  for (const [role, count] of roleCounts.entries()) {
    if (count > 0) {
      parts.push(`${count} ${role}`);
    }
  }

  return parts.length > 0 ? parts.join(" / ") : "0 instances";
}

export function progressPercent(value) {
  return Math.max(0, Math.min(100, value));
}

export function inferProgressOperationKind(pendingOperation, planeRecord, inFlightAssignments) {
  if (pendingOperation?.kind) {
    return pendingOperation.kind;
  }
  if (inFlightAssignments <= 0 || !planeRecord) {
    return "";
  }
  if (planeRecord.state === "running") {
    return "start";
  }
  if (planeRecord.state === "stopped") {
    return "stop";
  }
  return "apply";
}

export function buildOperationProgressModel({
  pendingOperation,
  selectedPlaneName,
  planeRecord,
  inFlightAssignments,
  failedAssignments,
  failedAssignmentMessage,
  observedInstanceCount,
  desiredInstanceCount,
  readyNodes,
  structuredProgress,
}) {
  if (structuredProgress) {
    const bytesDone =
      structuredProgress.bytes_done !== null && structuredProgress.bytes_done !== undefined
        ? compactBytes(structuredProgress.bytes_done)
        : null;
    const bytesTotal =
      structuredProgress.bytes_total !== null && structuredProgress.bytes_total !== undefined
        ? compactBytes(structuredProgress.bytes_total)
        : null;
    const transfer =
      bytesDone && bytesTotal ? `${bytesDone} / ${bytesTotal}` : bytesDone || bytesTotal || "";
    return {
      kind: pendingOperation?.kind || structuredProgress.phase || "apply",
      label: structuredProgress.title || "Applying plane state",
      progress: progressPercent(structuredProgress.percent ?? 0),
      detail: [structuredProgress.detail || "", transfer].filter(Boolean).join(" · "),
      complete: structuredProgress.phase === "completed",
      failed: structuredProgress.phase === "failed",
    };
  }

  const kind = inferProgressOperationKind(pendingOperation, planeRecord, inFlightAssignments);
  if (!kind) {
    return null;
  }

  const noAssignmentsInFlight = inFlightAssignments === 0;
  if (failedAssignments > 0) {
    const label =
      kind === "start"
        ? "Starting plane"
        : kind === "stop"
          ? "Stopping plane"
          : kind === "delete"
            ? "Deleting plane"
            : "Applying bundle";
    return {
      kind,
      label,
      progress: 100,
      detail: failedAssignmentMessage || "Host assignment failed and requires operator action.",
      complete: false,
      failed: true,
    };
  }

  if (kind === "start") {
    let progress = 18;
    let detail = "Controller accepted the start request.";
    if (planeRecord?.state === "running") {
      progress = 42;
      detail = "Plane state switched to running.";
    }
    if (inFlightAssignments > 0) {
      progress = 72;
      detail = "Host assignments are being applied.";
    }
    if (noAssignmentsInFlight && readyNodes > 0 && observedInstanceCount >= desiredInstanceCount) {
      progress = 100;
      detail = "Plane start converged on the node.";
    } else if (noAssignmentsInFlight && planeRecord?.state === "running") {
      progress = 84;
      detail = "Plane is running, waiting for final observation convergence.";
    }
    return {
      kind,
      label: "Starting plane",
      progress: progressPercent(progress),
      detail,
      complete: progress >= 100,
      failed: false,
    };
  }

  if (kind === "stop") {
    let progress = 18;
    let detail = "Controller accepted the stop request.";
    if (planeRecord?.state === "stopped") {
      progress = 42;
      detail = "Plane state switched to stopped.";
    }
    if (inFlightAssignments > 0) {
      progress = 72;
      detail = "Host assignments are removing runtime state.";
    }
    if (noAssignmentsInFlight && observedInstanceCount === 0) {
      progress = 100;
      detail = "Plane stop converged on the node.";
    } else if (noAssignmentsInFlight && planeRecord?.state === "stopped") {
      progress = 84;
      detail = "Plane is stopped, waiting for final observation convergence.";
    }
    return {
      kind,
      label: "Stopping plane",
      progress: progressPercent(progress),
      detail,
      complete: progress >= 100,
      failed: false,
    };
  }

  if (kind === "delete") {
    let progress = 18;
    let detail = "Controller accepted the delete request.";
    const targetPlaneMissing =
      pendingOperation?.planeName &&
      pendingOperation.planeName !== selectedPlaneName;
    if (targetPlaneMissing && noAssignmentsInFlight) {
      return {
        kind,
        label: "Deleting plane",
        progress: 100,
        detail: "Plane cleanup converged and the plane was removed from the registry.",
        complete: true,
        failed: false,
      };
    }
    if (planeRecord?.state === "deleting") {
      progress = 46;
      detail = "Plane state switched to deleting.";
    }
    if (inFlightAssignments > 0) {
      progress = 74;
      detail = "Host assignments are removing plane runtime and storage state.";
    }
    if (!planeRecord && noAssignmentsInFlight) {
      progress = 100;
      detail = "Plane cleanup converged and the plane was removed from the registry.";
    } else if (noAssignmentsInFlight && planeRecord?.state === "deleting") {
      progress = 88;
      detail = "Cleanup assignments finished, waiting for final registry removal.";
    }
    return {
      kind,
      label: "Deleting plane",
      progress: progressPercent(progress),
      detail,
      complete: progress >= 100,
      failed: false,
    };
  }

  let progress = 22;
  let detail = "Bundle apply request accepted by the controller.";
  if (planeRecord) {
    progress = 46;
    detail = "Plane record exists and desired state is persisted.";
  }
  if (inFlightAssignments > 0) {
    progress = 74;
    detail = "Host assignments are materializing the new plane state.";
  }
  if (noAssignmentsInFlight && readyNodes > 0 && observedInstanceCount >= desiredInstanceCount) {
    progress = 100;
    detail = "Bundle apply converged on the node.";
  } else if (noAssignmentsInFlight && planeRecord) {
    progress = 86;
    detail = "Desired state is applied, waiting for final observation convergence.";
  }
  return {
    kind,
    label: "Applying bundle",
    progress: progressPercent(progress),
    detail,
    complete: progress >= 100,
    failed: false,
  };
}

export function isRoutineEvent(event) {
  if (!event) {
    return false;
  }
  const category = event.category || "";
  const eventType = event.event_type || "";
  const severity = event.severity || "info";
  if (severity !== "info") {
    return false;
  }
  if (category === "host-observation" && eventType === "reported") {
    return true;
  }
  if (category === "host-registry" && eventType === "session-opened") {
    return true;
  }
  return false;
}

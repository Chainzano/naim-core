import { MODEL_LIBRARY_QUANTIZATION_FILTERS, normalizeModelLibraryItemQuantization } from "../modelLibrary.js";
import { hostConnected, hostGpuCount, hostName, hostRoles } from "./controls.jsx";

export function parseEnvText(value) {
  return value
    .split("\n")
    .map((line) => line.trim())
    .filter(Boolean)
    .reduce((env, line) => {
      const delimiter = line.indexOf("=");
      if (delimiter === -1) {
        return env;
      }
      const key = line.slice(0, delimiter).trim();
      const itemValue = line.slice(delimiter + 1).trim();
      if (!key) {
        return env;
      }
      env[key] = itemValue;
      return env;
    }, {});
}

export function renderEnvText(env) {
  if (!env || typeof env !== "object") {
    return "";
  }
  return Object.entries(env)
    .sort(([left], [right]) => left.localeCompare(right))
    .map(([key, value]) => `${key}=${value}`)
    .join("\n");
}

export function buildExtraAppState(overrides = {}) {
  return {
    name: "",
    enabled: true,
    image: "",
    startType: "command",
    startValue: "",
    envText: "",
    hostPort: "",
    containerPort: 8080,
    node: "",
    volumeEnabled: false,
    volumeName: "private-data",
    volumeType: "persistent",
    volumeSizeGb: 8,
    volumeMountPath: "/naim/private",
    volumeAccess: "rw",
    ...overrides,
  };
}

export function appEntryFromDesiredState(app) {
  const start = app?.start || {};
  const publish =
    Array.isArray(app?.publish) && app.publish.length > 0 ? app.publish[0] : {};
  const volume =
    Array.isArray(app?.volumes) && app.volumes.length > 0 ? app.volumes[0] : {};
  return buildExtraAppState({
    name: app?.name || "",
    enabled: app?.enabled ?? true,
    image: app?.image || "",
    startType: start.type || "command",
    startValue: start.script_ref || start.command || "",
    envText: renderEnvText(app?.env),
    hostPort: publish.host_port ?? "",
    containerPort: Number(publish.container_port ?? 8080),
    node: app?.node || "",
    volumeEnabled: Boolean(volume?.name),
    volumeName: volume?.name || "private-data",
    volumeType: volume?.type || "persistent",
    volumeSizeGb: Number(volume?.size_gb ?? 8),
    volumeMountPath: volume?.mount_path || "/naim/private",
    volumeAccess: volume?.access || "rw",
  });
}

export function buildDesiredStateAppFromEntry(entry, includeName = false) {
  const rendered = {
    enabled: entry?.enabled ?? true,
    image: String(entry?.image || "").trim(),
  };
  if (includeName) {
    rendered.name = String(entry?.name || "").trim();
    rendered.primary = false;
  }
  if (String(entry?.startValue || "").trim()) {
    rendered.start =
      entry?.startType === "script"
        ? { type: "script", script_ref: String(entry.startValue).trim() }
        : { type: "command", command: String(entry.startValue).trim() };
  }
  const env = parseEnvText(String(entry?.envText || ""));
  if (Object.keys(env).length > 0) {
    rendered.env = env;
  }
  if (String(entry?.node || "").trim()) {
    rendered.node = String(entry.node).trim();
  }
  const hostPort = Number(entry?.hostPort);
  const containerPort = Number(entry?.containerPort);
  if (Number.isFinite(hostPort) && hostPort > 0 && Number.isFinite(containerPort) && containerPort > 0) {
    rendered.publish = [
      {
        host_ip: "127.0.0.1",
        host_port: hostPort,
        container_port: containerPort,
      },
    ];
  }
  if (entry?.volumeEnabled) {
    rendered.volumes = [
      {
        name: String(entry?.volumeName || "").trim() || "private-data",
        type: entry?.volumeType || "persistent",
        size_gb: parseNumber(entry?.volumeSizeGb, 8),
        mount_path: String(entry?.volumeMountPath || "").trim() || "/naim/private",
        access: entry?.volumeAccess || "rw",
      },
    ];
  }
  return rendered;
}

export function normalizeSearchText(value) {
  return String(value || "").trim().toLowerCase();
}

export function modelLibraryPaths(item) {
  if (Array.isArray(item?.paths) && item.paths.length > 0) {
    return item.paths.map((path) => String(path || "").trim()).filter(Boolean);
  }
  return String(item?.path || "").trim() ? [String(item.path).trim()] : [];
}

export function inferModelFormat(item) {
  const explicit = String(item?.format || "").trim().toLowerCase();
  if (explicit) {
    return explicit;
  }
  const paths = modelLibraryPaths(item);
  return paths.some((path) => path.toLowerCase().endsWith(".gguf")) ? "gguf" : "";
}

export function inferModelQuantization(item) {
  const explicit = normalizeModelLibraryItemQuantization(item?.quantization);
  if (explicit !== "base") {
    return explicit;
  }
  const text = normalizeSearchText([item?.name, item?.model_id, item?.path, ...modelLibraryPaths(item)].join(" "));
  for (const quantization of MODEL_LIBRARY_QUANTIZATION_FILTERS) {
    if (quantization === "base") {
      continue;
    }
    if (text.includes(quantization.toLowerCase())) {
      return quantization;
    }
  }
  return explicit;
}

export function isWhisperModelLibraryItem(item) {
  const format = inferModelFormat(item);
  if (format === "whisper.cpp" || format === "whisper") {
    return true;
  }
  const text = normalizeSearchText([item?.name, item?.model_id, item?.path, ...modelLibraryPaths(item)].join(" "));
  return text.includes("whisper") || /(^|\/)ggml-[^/]+\.bin$/.test(text);
}

export function whisperModelMountPath(item) {
  const name = String(item?.name || item?.path?.split("/").pop() || "model.bin").trim() || "model.bin";
  return `/models/whisper/${name}`;
}

export function isTtsModelLibraryItem(item) {
  const format = inferModelFormat(item);
  if (["tts/qwen3-tts", "qwen3-tts"].includes(format)) {
    return true;
  }
  const text = normalizeSearchText([item?.name, item?.model_id, item?.path, ...modelLibraryPaths(item)].join(" "));
  return text.includes("qwen3-tts") || text.includes("text-to-speech");
}

export function normalizeNodeName(value) {
  return String(value || "").trim();
}

export function isLocalNodeName(value) {
  const name = normalizeNodeName(value).toLowerCase();
  return name === "local-hostd" || name === "hostd-node" || name === "localhost";
}

export function buildHostNodeOptions(hostdHosts) {
  const byName = new Map();
  for (const host of Array.isArray(hostdHosts) ? hostdHosts : []) {
    const name = hostName(host);
    if (!name || byName.has(name)) {
      continue;
    }
    byName.set(name, host);
  }
  return [...byName.values()].sort((left, right) => {
    const leftConnected = hostConnected(left) ? 0 : 1;
    const rightConnected = hostConnected(right) ? 0 : 1;
    if (leftConnected !== rightConnected) {
      return leftConnected - rightConnected;
    }
    const leftLocal = isLocalNodeName(hostName(left)) ? 0 : 1;
    const rightLocal = isLocalNodeName(hostName(right)) ? 0 : 1;
    if (leftLocal !== rightLocal) {
      return leftLocal - rightLocal;
    }
    return hostName(left).localeCompare(hostName(right));
  });
}

export function hostHasStorageCapability(host) {
  const roles = hostRoles(host);
  return (
    roles.includes("storage") ||
    host?.role_eligible === true ||
    Boolean(host?.storage_root || host?.capabilities?.storage_root || host?.capacity_summary?.storage_root)
  );
}

export function hostHasExecutionCapability(host) {
  const roles = hostRoles(host);
  return (
    roles.includes("worker") ||
    roles.includes("infer") ||
    roles.includes("compute") ||
    hostGpuCount(host) > 0 ||
    hostConnected(host)
  );
}

export function hostPurposeRank(host, purpose) {
  const roles = hostRoles(host);
  if (purpose === "storage") {
    if (roles.includes("storage") || host?.storage_role_enabled === true) {
      return 0;
    }
    if (Boolean(host?.storage_root || host?.capabilities?.storage_root || host?.capacity_summary?.storage_root)) {
      return 1;
    }
    return 2;
  }
  if (
    roles.includes("worker") ||
    roles.includes("infer") ||
    roles.includes("compute") ||
    hostGpuCount(host) > 0
  ) {
    return 0;
  }
  return 1;
}

export function chooseDefaultPlaneNode(hostdHosts, purpose = "execution") {
  const hosts = buildHostNodeOptions(hostdHosts);
  const connectedLocal = hosts.find((host) => hostConnected(host) && isLocalNodeName(hostName(host)));
  if (connectedLocal) {
    return hostName(connectedLocal);
  }
  const matchesPurpose = (host) =>
    purpose === "storage" ? hostHasStorageCapability(host) : hostHasExecutionCapability(host);
  const candidates = hosts.filter(matchesPurpose);
  const connectedCandidates = candidates
    .filter(hostConnected)
    .sort((left, right) => {
      const leftRank = hostPurposeRank(left, purpose);
      const rightRank = hostPurposeRank(right, purpose);
      if (leftRank !== rightRank) {
        return leftRank - rightRank;
      }
      return hostName(left).localeCompare(hostName(right));
    });
  if (connectedCandidates.length > 0) {
    return hostName(connectedCandidates[0]);
  }
  const localCandidate = candidates.find((host) => isLocalNodeName(hostName(host)));
  if (localCandidate) {
    return hostName(localCandidate);
  }
  if (candidates.length > 0) {
    return hostName(candidates[0]);
  }
  const anyLocal = hosts.find((host) => isLocalNodeName(hostName(host)));
  if (anyLocal) {
    return hostName(anyLocal);
  }
  return hosts[0] ? hostName(hosts[0]) : "local-hostd";
}

export function buildUserStorageSearchHaystack(user) {
  return [
    user?.id,
    user?.name,
    user?.public_key,
    user?.fingerprint,
    user?.last_authorized_at,
    user?.created_at,
    user?.updated_at,
  ]
    .map((item) => String(item || "").toLowerCase())
    .join(" ");
}

export function filterUserStorageItems(items, filter) {
  const needle = String(filter || "").trim().toLowerCase();
  const users = Array.isArray(items) ? items : [];
  if (!needle) {
    return users;
  }
  return users.filter((item) => buildUserStorageSearchHaystack(item).includes(needle));
}

export function parseNumber(value, fallback) {
  const parsed = Number(value);
  return Number.isFinite(parsed) && parsed > 0 ? parsed : fallback;
}

export function slugifyPlaneName(value, fallback = "plane") {
  const normalized = String(value || "")
    .trim()
    .toLowerCase()
    .replace(/[^a-z0-9]+/g, "-")
    .replace(/^-+|-+$/g, "");
  return normalized || fallback;
}

export function deriveServedModelName(planeName) {
  return slugifyPlaneName(planeName, "model");
}

export function deriveServerName(planeName) {
  return `${slugifyPlaneName(planeName, "plane")}.local`;
}

export function deriveVllmTunedConfigFolder(planeName) {
  return `/naim/shared/control/${slugifyPlaneName(planeName, "plane")}/vllm-tuned-configs`;
}

export function syncDerivedPlaneFields(form) {
  const next = { ...form };
  if (!next.servedModelNameManual) {
    next.servedModelName = deriveServedModelName(next.planeName);
  }
  if (!next.serverNameManual) {
    next.serverName = deriveServerName(next.planeName);
  }
  return next;
}

export function normalizeShareModeGpuFraction(shareMode, gpuFraction) {
  if (shareMode === "exclusive") {
    return 1;
  }
  const parsed = Number(gpuFraction);
  return Number.isFinite(parsed) && parsed > 0 ? parsed : 1;
}

export function parseGpuMemoryText(value) {
  return value
    .split(",")
    .map((item) => item.trim())
    .filter(Boolean)
    .reduce((acc, item) => {
      const delimiter = item.indexOf("=");
      if (delimiter === -1) {
        return acc;
      }
      const gpu = item.slice(0, delimiter).trim();
      const memory = Number(item.slice(delimiter + 1).trim());
      if (!gpu || !Number.isFinite(memory) || memory <= 0) {
        return acc;
      }
      acc[gpu] = memory;
      return acc;
    }, {});
}

export function renderGpuMemoryText(gpuMemoryMb) {
  if (!gpuMemoryMb || typeof gpuMemoryMb !== "object") {
    return "";
  }
  return Object.entries(gpuMemoryMb)
    .map(([gpu, memory]) => `${gpu}=${memory}`)
    .join(",");
}

export function normalizeTopologyNodes(nodes) {
  if (!Array.isArray(nodes)) {
    return [];
  }
  return nodes.map((node) => ({
    name: node?.name || "",
    executionMode: node?.executionMode || node?.execution_mode || "mixed",
    gpuMemoryText: node?.gpuMemoryText || renderGpuMemoryText(node?.gpu_memory_mb),
  }));
}

export function normalizeWorkerAssignments(assignments) {
  if (!Array.isArray(assignments)) {
    return [];
  }
  return assignments.map((assignment) => ({
    node: assignment?.node || "",
    gpuDevice: assignment?.gpuDevice || assignment?.gpu_device || "",
  }));
}

export function deriveExecutionNodeFromDesiredStateV2(value) {
  const placementNode = String(
    value?.placement?.execution_node || value?.placement?.primary_node || "",
  ).trim();
  if (placementNode) {
    return placementNode;
  }
  const inferNode = String(value?.infer?.node || "").trim();
  if (inferNode) {
    return inferNode;
  }
  const workerNode = String(value?.worker?.node || "").trim();
  if (workerNode) {
    return workerNode;
  }
  const primaryAppNode = String(
    (Array.isArray(value?.apps)
      ? (value.apps.find((item) => item?.primary) || value.apps[0])?.node
      : value?.app?.node) || "",
  ).trim();
  const appNode = primaryAppNode;
  if (appNode) {
    return appNode;
  }
  const topologyNode = Array.isArray(value?.topology?.nodes)
    ? value.topology.nodes.find((item) => String(item?.name || "").trim())
    : null;
  if (topologyNode?.name) {
    return String(topologyNode.name).trim();
  }
  return "local-hostd";
}

// One GPU for all workers ("1"), or one GPU for each worker ("2, 3").
export function splitWorkerGpuDevices(value) {
  return String(value || "")
    .split(",")
    .map((item) => item.trim())
    .filter(Boolean);
}

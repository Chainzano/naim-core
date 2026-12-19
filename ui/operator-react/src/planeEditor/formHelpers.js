import { MODEL_LIBRARY_QUANTIZATION_FILTERS, normalizeModelLibraryItemQuantization } from "../modelLibrary.js";
import { hostConnected, hostGpuCount, hostName, hostRoles } from "./controls.jsx";

// One NAME=value in each line. A value keeps its spaces.
export function parseEnvText(value) {
  const env = {};
  for (const line of value.split(/\r?\n/)) {
    const delimiter = line.indexOf("=");
    const name = line.slice(0, Math.max(delimiter, 0)).trim();
    if (name) {
      env[name] = line.slice(delimiter + 1);
    }
  }
  return env;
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
  // The role says more than the GPU: the controller refuses GPU work on a
  // storage node that has one.
  const execution = host?.derived_role
    ? roles.includes("compute")
    : roles.includes("infer") || roles.includes("compute") || hostGpuCount(host) > 0;
  return execution ? 0 : 1;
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

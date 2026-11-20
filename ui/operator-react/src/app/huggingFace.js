// Read-only Hugging Face Hub lookups for the Add model page. The browser asks the
// public Hub API; the controller keeps the account token and does the download.
const HUB_ORIGIN = "https://huggingface.co";

export function parseHuggingFaceRepo(value) {
  const raw = String(value || "").trim();
  if (!raw) {
    return { repo: "", revision: "" };
  }
  const withoutOrigin = raw.replace(/^https?:\/\/(www\.)?huggingface\.co\//i, "").replace(/^\/+|\/+$/g, "");
  const parts = withoutOrigin.split("/");
  const repo = parts.length >= 2 ? `${parts[0]}/${parts[1]}` : "";
  const revision = parts[2] === "tree" || parts[2] === "blob" ? parts[3] || "" : "";
  return /^[\w.-]+\/[\w.-]+$/.test(repo) ? { repo, revision } : { repo: "", revision: "" };
}

// GGUF quantization label from a file name, for example Q4_K_M or BF16.
export function ggufQuantization(fileName) {
  const base = String(fileName || "").split("/").pop().replace(/-\d{5}-of-\d{5}(?=\.gguf$)/i, "");
  const match = /[-_.]((?:I?Q\d+(?:_[A-Z0-9]+)*)|BF16|F16|F32)\.gguf$/i.exec(base);
  return match ? match[1].toUpperCase() : base.replace(/\.gguf$/i, "");
}

// Groups the GGUF files of a repository by quantization. Split files stay together.
export function ggufVariants(siblings) {
  const groups = new Map();
  for (const sibling of Array.isArray(siblings) ? siblings : []) {
    const name = sibling?.rfilename || "";
    if (!/\.gguf$/i.test(name) || /mmproj/i.test(name)) {
      continue;
    }
    const key = name.replace(/-\d{5}-of-\d{5}(?=\.gguf$)/i, "");
    const group = groups.get(key) || { key, quantization: ggufQuantization(name), files: [], size: 0 };
    group.files.push(name);
    group.size += Number(sibling?.size || sibling?.lfs?.size || 0);
    groups.set(key, group);
  }
  return [...groups.values()].sort((left, right) => left.quantization.localeCompare(right.quantization));
}

export function huggingFaceFileUrl(repo, revision, file) {
  const encodedFile = file.split("/").map(encodeURIComponent).join("/");
  return `${HUB_ORIGIN}/${repo}/resolve/${encodeURIComponent(revision || "main")}/${encodedFile}`;
}

// Model id and Model Library folder from the repository name and an optional variant.
export function deriveModelTarget(repo, quantization = "") {
  const name = String(repo || "").split("/").pop() || "";
  return {
    modelId: quantization ? `${name}-${quantization}` : name,
    subdir: quantization ? `${repo}/${quantization}` : repo,
  };
}

export async function fetchHuggingFaceRepo(repo, revision = "main", { signal } = {}) {
  const path = revision && revision !== "main"
    ? `/api/models/${repo}/revision/${encodeURIComponent(revision)}`
    : `/api/models/${repo}`;
  const response = await fetch(`${HUB_ORIGIN}${path}?blobs=true`, { signal, credentials: "omit" });
  if (response.status === 401 || response.status === 404) {
    return { found: false };
  }
  if (!response.ok) {
    throw new Error(`Hugging Face answered ${response.status}.`);
  }
  const payload = await response.json();
  return {
    found: true,
    gated: payload.gated || false,
    private: Boolean(payload.private),
    siblings: Array.isArray(payload.siblings) ? payload.siblings : [],
    sha: payload.sha || "",
  };
}

// Hugging Face names and addresses for the Add model page.
import { fetchJson, modelLibraryPath } from "./api.js";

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

// The controller asks the Hub: the access terms, the files and the GGUF files by quantization.
export async function inspectHuggingFaceRepo(repo, revision, { signal } = {}) {
  const result = await fetchJson(modelLibraryPath("inspection"), {
    method: "POST",
    body: JSON.stringify({ source_repo: repo, source_revision: revision || "main" }),
    signal,
  });
  // fetchJson gives an empty object for a body that is cut or stopped.
  if (typeof result.found !== "boolean") {
    throw new Error("the controller did not give a complete answer");
  }
  return result;
}

// Hugging Face names and addresses for the Add model page.
import { fetchJson, modelLibraryPath } from "./api.js";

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

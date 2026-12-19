import { afterEach, describe, expect, it, vi } from "vitest";
import { deriveModelTarget, huggingFaceFileUrl, inspectHuggingFaceRepo, parseHuggingFaceRepo } from "./huggingFace.js";

describe("Hugging Face helpers", () => {
  afterEach(() => vi.unstubAllGlobals());

  it("asks the controller for the repository", async () => {
    const fetch = vi.fn(async () => Response.json({ found: false }));
    vi.stubGlobal("fetch", fetch);
    expect(await inspectHuggingFaceRepo("a/b", "")).toEqual({ found: false });
    expect(fetch.mock.calls[0][0]).toContain("/api/v1/model-library/inspection");
    expect(JSON.parse(fetch.mock.calls[0][1].body)).toEqual({ source_repo: "a/b", source_revision: "main" });
  });

  it("does not show a cut answer as a repository that is not found", async () => {
    vi.stubGlobal("fetch", async () => new Response("{\"found\":"));
    await expect(inspectHuggingFaceRepo("a/b", "main")).rejects.toThrow("complete answer");
  });

  it("accepts a repository name or its address", () => {
    expect(parseHuggingFaceRepo("Qwen/Qwen3-8B-GGUF")).toEqual({ repo: "Qwen/Qwen3-8B-GGUF", revision: "" });
    expect(parseHuggingFaceRepo("https://huggingface.co/Qwen/Qwen3-8B/tree/v2")).toEqual({ repo: "Qwen/Qwen3-8B", revision: "v2" });
    expect(parseHuggingFaceRepo("not a repo")).toEqual({ repo: "", revision: "" });
  });

  it("derives the model id, folder and file address", () => {
    expect(deriveModelTarget("Qwen/Qwen3-8B")).toEqual({ modelId: "Qwen3-8B", subdir: "Qwen/Qwen3-8B" });
    expect(deriveModelTarget("Qwen/Qwen3-8B-GGUF", "Q4_K_M")).toEqual({ modelId: "Qwen3-8B-GGUF-Q4_K_M", subdir: "Qwen/Qwen3-8B-GGUF/Q4_K_M" });
    expect(huggingFaceFileUrl("Qwen/Q", "", "dir/a b.gguf")).toBe("https://huggingface.co/Qwen/Q/resolve/main/dir/a%20b.gguf");
  });
});

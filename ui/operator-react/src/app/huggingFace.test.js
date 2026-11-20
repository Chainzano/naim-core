import { describe, expect, it } from "vitest";
import { deriveModelTarget, ggufQuantization, ggufVariants, huggingFaceFileUrl, parseHuggingFaceRepo } from "./huggingFace.js";

describe("Hugging Face helpers", () => {
  it("accepts a repository name or its address", () => {
    expect(parseHuggingFaceRepo("Qwen/Qwen3-8B-GGUF")).toEqual({ repo: "Qwen/Qwen3-8B-GGUF", revision: "" });
    expect(parseHuggingFaceRepo("https://huggingface.co/Qwen/Qwen3-8B/tree/v2")).toEqual({ repo: "Qwen/Qwen3-8B", revision: "v2" });
    expect(parseHuggingFaceRepo("not a repo")).toEqual({ repo: "", revision: "" });
  });

  it("groups GGUF files by quantization and keeps split files together", () => {
    const variants = ggufVariants([
      { rfilename: "README.md" },
      { rfilename: "model-Q4_K_M.gguf", size: 4 },
      { rfilename: "model-BF16-00001-of-00002.gguf", size: 8 },
      { rfilename: "model-BF16-00002-of-00002.gguf", size: 8 },
      { rfilename: "mmproj-model-f16.gguf", size: 1 },
    ]);
    expect(variants.map((item) => [item.quantization, item.files.length, item.size])).toEqual([
      ["BF16", 2, 16],
      ["Q4_K_M", 1, 4],
    ]);
    expect(ggufQuantization("x/Model.IQ3_XS.gguf")).toBe("IQ3_XS");
  });

  it("derives the model id, folder and file address", () => {
    expect(deriveModelTarget("Qwen/Qwen3-8B")).toEqual({ modelId: "Qwen3-8B", subdir: "Qwen/Qwen3-8B" });
    expect(deriveModelTarget("Qwen/Qwen3-8B-GGUF", "Q4_K_M")).toEqual({ modelId: "Qwen3-8B-GGUF-Q4_K_M", subdir: "Qwen/Qwen3-8B-GGUF/Q4_K_M" });
    expect(huggingFaceFileUrl("Qwen/Q", "", "dir/a b.gguf")).toBe("https://huggingface.co/Qwen/Q/resolve/main/dir/a%20b.gguf");
  });
});

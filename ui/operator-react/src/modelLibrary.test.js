import {describe, expect, it} from "vitest";

import {
  normalizeModelLibraryJobKind,
  canAutomaticallySelectModel,
  countModelsUsedByRunningPlanes,
  defaultModelDownloadTarget,
  detectModelSourceFormat,
  eligibleModelStorageNodes,
  modelDownloadTransportLabel,
  modelLibraryJobProgress,
  normalizeModelDownloadSourceUrls,
  normalizeModelLibraryItemQuantization,
  shouldShowGgufConversionOptions,
} from "./modelLibrary.js";
import { isActiveModelDeletion, modelDeletionSummary } from "./app/modelLibraryView.js";

it("excludes experimental or unchecked training output from automatic selection",
   () => {
     expect(canAutomaticallySelectModel({
       source_run_id : "run",
       model_status : "experimental"
     })).toBe(false);
     expect(canAutomaticallySelectModel({source_run_id : "run"})).toBe(false);
     expect(canAutomaticallySelectModel({
       source_run_id : "run",
       acceptance : {status : "accepted"},
       automatic_selection_eligible : true
     })).toBe(true);
     expect(canAutomaticallySelectModel({
       path : "/models/original"
     })).toBe(true);
   });

describe("models used by running planes", () => {
  it("counts the LLM and voice models once per source", () => {
    expect(countModelsUsedByRunningPlanes([
      {
        state: "running",
        model_refs: [
          { name: "llm", source_path: "/models/llm.gguf" },
          { name: "Qwen3-TTS", source_path: "/models/qwen3-tts" },
          { name: "Qwen3-TTS", source_path: "/models/qwen3-tts" },
          { name: "Whisper", source_path: "/models/whisper.bin" },
        ],
      },
      {
        state: "stopped",
        model_refs: [{ name: "other", source_path: "/models/other.gguf" }],
      },
    ])).toBe(3);
  });
});

describe("model library uploader helpers", () => {
  it("detects GGUF and safetensors sources from URLs", () => {
    expect(
      detectModelSourceFormat("https://example.com/models/demo.gguf"),
    ).toBe("gguf");
    expect(
      detectModelSourceFormat("https://example.com/model-00001.safetensors"),
    ).toBe("safetensors");
  });

  it("treats safetensors plus HF metadata files as safetensors source", () => {
    expect(
      detectModelSourceFormat([
        "https://huggingface.co/example/model/config.json",
        "https://huggingface.co/example/model/chat_template.jinja",
        "https://huggingface.co/example/model/tokenizer.json",
        "https://huggingface.co/example/model/model-00001-of-00002.safetensors",
        "https://huggingface.co/example/model/model-00002-of-00002.safetensors",
      ]),
    ).toBe("safetensors");
  });

  it("normalizes source URL textarea input", () => {
    expect(
      normalizeModelDownloadSourceUrls(
        " https://example.com/a.gguf \n\nhttps://example.com/b.gguf ",
      ),
    ).toEqual(["https://example.com/a.gguf", "https://example.com/b.gguf"]);
  });

  it("shows GGUF conversion controls only for safetensors to GGUF jobs", () => {
    expect(shouldShowGgufConversionOptions("safetensors", "gguf")).toBe(true);
    expect(shouldShowGgufConversionOptions("gguf", "gguf")).toBe(false);
    expect(shouldShowGgufConversionOptions("safetensors", "safetensors")).toBe(false);
  });

  it("selects the only connected storage-capable node as the default target", () => {
    expect(
      defaultModelDownloadTarget({
        roots: ["/models"],
        nodes: [
          {
            node_name: "local-hostd",
            role_eligible: true,
            registration_state: "registered",
            session_state: "connected",
            storage_root: "/srv/naim",
          },
        ],
      }),
    ).toEqual({ targetNodeName: "local-hostd", targetRoot: "" });
  });

  it("falls back to a manual root when storage node selection is ambiguous", () => {
    const nodes = [
      {
        node_name: "node-a",
        role_eligible: true,
        registration_state: "registered",
        session_state: "connected",
        storage_root: "/srv/a",
      },
      {
        node_name: "node-b",
        role_eligible: true,
        registration_state: "registered",
        session_state: "connected",
        storage_root: "/srv/b",
      },
    ];
    expect(eligibleModelStorageNodes(nodes)).toHaveLength(2);
    expect(defaultModelDownloadTarget({ roots: ["/models"], nodes })).toEqual({
      targetNodeName: "",
      targetRoot: "/models",
    });
  });

  it("calculates progress for acquiring model download jobs", () => {
    expect(
      modelLibraryJobProgress({
        status: "running",
        phase: "acquiring-model",
        bytes_done: 25,
        bytes_total: 100,
      }),
    ).toBe(25);
  });

  it("does not report progress without a valid byte total", () => {
    expect(
      modelLibraryJobProgress({
        status: "running",
        phase: "acquiring-model",
        bytes_done: 25,
        bytes_total: null,
      }),
    ).toBe(null);
  });

  it("normalizes vLLM FP8 scale artifacts as a quantization type", () => {
    expect(normalizeModelLibraryItemQuantization("vllm_fp8_scales")).toBe(
      "VLLM_FP8_SCALES",
    );
    expect(normalizeModelLibraryItemQuantization("vllm/fp8-scales")).toBe(
      "VLLM_FP8_SCALES",
    );
  });

  it("names the download method of a job", () => {
    expect(modelDownloadTransportLabel("http")).toBe("HTTP with resume");
    expect(modelDownloadTransportLabel("xet")).toBe("Hugging Face client (Xet)");
    expect(modelDownloadTransportLabel(undefined)).toBe("Hugging Face client (Xet)");
  });

  it("keeps the kind of a job and never makes an unknown kind a download", () => {
    expect(["download", " Quantization ", "deletion", "other", undefined].map(normalizeModelLibraryJobKind))
      .toEqual(["download", "quantization", "deletion", "other", ""]);
  });

  it("describes a model deletion", () => {
    const job = { job_kind: "deletion", status: "running", node_name: "store01" };
    expect(isActiveModelDeletion(job)).toBe(true);
    expect(isActiveModelDeletion({ ...job, job_kind: "download" })).toBe(false);
    expect(modelDeletionSummary(job)).toBe("Files are being deleted on the node store01.");
    expect(modelDeletionSummary({ status: "failed", deleted_paths: ["/a"], remaining_paths: ["/b", "/c"] }))
      .toBe("Files deleted: 1. Files left: 2.");
  });
});

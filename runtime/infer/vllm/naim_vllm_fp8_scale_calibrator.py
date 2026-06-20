#!/usr/bin/env python3
"""Generate NAIM FP8 scale artifacts for vLLM hybrid models."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
from typing import Iterable

import torch
from safetensors.torch import save_file


DEFAULT_PROMPTS = [
    "Кратко ответь на русском языке: который час и как проверить текущее время в системе?",
    "Объясни, как безопасно выключить кондиционер через десять минут.",
    "Составь короткий план диагностики ошибки авторизации устройства в локальной сети.",
    "Write a concise C++ function that clamps an integer into a range.",
    "Summarize how a local assistant should decide whether to use web search.",
]

FP8_E4M3_MAX = 448.0


def _normalize_scale_name(name: str) -> str:
    # vLLM Qwen3.5 named_modules() exposes language_model.model.*, but the
    # checkpoint loader accepts scale parameters in model.language_model.*.
    if name.startswith("language_model.model."):
        return "model.language_model." + name.removeprefix("language_model.model.")
    return name


def _read_prompts(path: str | None) -> list[str]:
    if not path:
        return DEFAULT_PROMPTS
    result: list[str] = []
    for line in Path(path).read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line:
            result.append(line)
    if not result:
        raise RuntimeError(f"prompts file is empty: {path}")
    return result


def _patch_hybrid_guard() -> None:
    from vllm.model_executor.models import config as model_config

    def verify_and_update_config(cls, vllm_config):
        cache_config = vllm_config.cache_config
        if cache_config.calculate_kv_scales:
            print(
                "[naim-vllm-calibrator] preserving calculate_kv_scales for "
                f"offline calibration of {vllm_config.model_config.model}",
                flush=True,
            )
        model_config.MambaModelConfig.verify_and_update_config(vllm_config)

    model_config.HybridAttentionMambaModelConfig.verify_and_update_config = classmethod(
        verify_and_update_config
    )


def _patch_scale_accumulators() -> None:
    from vllm.model_executor.layers.attention.attention import Attention
    from vllm.model_executor.layers.attention.mla_attention import MLAAttention

    def accumulate_scalar(current: torch.Tensor, candidate: torch.Tensor) -> None:
        candidate = torch.nan_to_num(candidate.detach().float(), nan=0.0, posinf=0.0, neginf=0.0)
        if candidate.numel() != 1:
            candidate = candidate.max().reshape(())
        current.copy_(torch.maximum(current.detach().float(), candidate.reshape(())))

    def attention_calc(self, query, key, value) -> None:
        accumulate_scalar(self._q_scale, torch.abs(query).max() / self.q_range)
        accumulate_scalar(self._k_scale, torch.abs(key).max() / self.k_range)
        accumulate_scalar(self._v_scale, torch.abs(value).max() / self.v_range)
        self._q_scale_float = self._q_scale.item()
        self._k_scale_float = self._k_scale.item()
        self._v_scale_float = self._v_scale.item()
        self._prob_scale.copy_(torch.tensor(1.0 / FP8_E4M3_MAX, device=self._prob_scale.device))
        self._prob_scale_float = self._prob_scale.item()

    def mla_calc(self, q, kv_c_normed, k_pe) -> None:
        q_range = getattr(self, "q_range", torch.tensor(1.0, device=q.device))
        k_range = getattr(self, "k_range", torch.tensor(1.0, device=q.device))
        v_range = getattr(self, "v_range", torch.tensor(1.0, device=q.device))
        accumulate_scalar(self._q_scale, torch.abs(q).max() / q_range)
        kv_abs_max = torch.abs(kv_c_normed).max()
        accumulate_scalar(self._k_scale, kv_abs_max / k_range)
        accumulate_scalar(self._v_scale, kv_abs_max / v_range)
        self._q_scale_float = self._q_scale.item()
        self._k_scale_float = self._k_scale.item()
        self._v_scale_float = self._v_scale.item()
        self._prob_scale.copy_(torch.tensor(1.0 / FP8_E4M3_MAX, device=self._prob_scale.device))
        self._prob_scale_float = self._prob_scale.item()

    Attention.calc_kv_scales = attention_calc
    MLAAttention.calc_kv_scales = mla_calc


def _iter_attention_modules(model) -> Iterable[tuple[str, torch.nn.Module]]:
    for name, module in model.named_modules():
        if all(hasattr(module, attr) for attr in ("_q_scale", "_k_scale", "_v_scale", "_prob_scale")):
            yield name, module


def _enable_layer_collection(model) -> int:
    count = 0
    for _, module in _iter_attention_modules(model):
        module.calculate_kv_scales = True
        count += 1
    return count


def _reset_layer_collection(model) -> int:
    count = 0
    for _, module in _iter_attention_modules(model):
        module._q_scale.zero_()
        module._k_scale.zero_()
        module._v_scale.zero_()
        module._prob_scale.zero_()
        module._q_scale_float = 0.0
        module._k_scale_float = 0.0
        module._v_scale_float = 0.0
        module._prob_scale_float = 0.0
        module.calculate_kv_scales = True
        count += 1
    return count


def _export_scales(model, output_dir: Path, prompts: list[str], model_path: str) -> None:
    tensors: dict[str, torch.Tensor] = {}
    layer_count = 0
    for name, module in _iter_attention_modules(model):
        layer_count += 1
        for suffix, attr in (
            ("q_scale", "_q_scale"),
            ("k_scale", "_k_scale"),
            ("v_scale", "_v_scale"),
            ("prob_scale", "_prob_scale"),
        ):
            value = getattr(module, attr).detach().float().cpu().reshape(())
            if value.item() <= 0.0:
                raise RuntimeError(f"invalid {suffix} for {name}: {value.item()}")
            tensors[_normalize_scale_name(f"{name}.{suffix}")] = value

    if not tensors:
        raise RuntimeError("no attention scale tensors were collected")

    output_dir.mkdir(parents=True, exist_ok=True)
    artifact_path = output_dir / "model.safetensors"
    save_file(tensors, str(artifact_path))
    manifest = {
        "version": 1,
        "model": model_path,
        "artifact": str(artifact_path),
        "attention_layers": layer_count,
        "scale_tensors": len(tensors),
        "prompts": prompts,
    }
    (output_dir / "manifest.json").write_text(
        json.dumps(manifest, ensure_ascii=False, indent=2) + "\n",
        encoding="utf-8",
    )
    print(
        "[naim-vllm-calibrator] exported "
        f"{len(tensors)} scale tensors from {layer_count} attention layers to {artifact_path}",
        flush=True,
    )


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", required=True)
    parser.add_argument("--output-dir", required=True)
    parser.add_argument("--prompts-file")
    parser.add_argument("--max-tokens", type=int, default=16)
    parser.add_argument("--max-model-len", type=int, default=8192)
    parser.add_argument("--gpu-memory-utilization", type=float, default=0.62)
    parser.add_argument("--tensor-parallel-size", type=int, default=1)
    parser.add_argument("--pipeline-parallel-size", type=int, default=1)
    parser.add_argument("--dtype", default="auto")
    parser.add_argument("--quantization", default="fp8")
    parser.add_argument("--kv-cache-dtype", default="fp8")
    parser.add_argument("--attention-backend", default="TRITON_ATTN")
    parser.add_argument("--moe-backend", default="triton")
    parser.add_argument("--gdn-prefill-backend", default="triton")
    parser.add_argument("--served-model-name")
    args = parser.parse_args()

    os.environ.setdefault("VLLM_ENABLE_V1_MULTIPROCESSING", "0")
    os.environ.setdefault("VLLM_USE_FLASHINFER_SAMPLER", "0")
    os.environ.setdefault("VLLM_ATTENTION_BACKEND", args.attention_backend)
    os.environ.setdefault("VLLM_MOE_BACKEND", args.moe_backend)
    os.environ.setdefault("VLLM_GDN_PREFILL_BACKEND", args.gdn_prefill_backend)
    _patch_hybrid_guard()
    _patch_scale_accumulators()

    from vllm import LLM, SamplingParams

    prompts = _read_prompts(args.prompts_file)
    llm = LLM(
        model=args.model,
        served_model_name=args.served_model_name,
        dtype=args.dtype,
        quantization=args.quantization or None,
        kv_cache_dtype=args.kv_cache_dtype,
        calculate_kv_scales=True,
        enforce_eager=True,
        max_model_len=args.max_model_len,
        gpu_memory_utilization=args.gpu_memory_utilization,
        tensor_parallel_size=args.tensor_parallel_size,
        pipeline_parallel_size=args.pipeline_parallel_size,
        attention_backend=args.attention_backend,
        moe_backend=args.moe_backend,
        gdn_prefill_backend=args.gdn_prefill_backend,
        enable_flashinfer_autotune=False,
        trust_remote_code=False,
    )
    runner = llm.llm_engine.model_executor.driver_worker.model_runner
    model = runner.model
    layers = _reset_layer_collection(model)
    if layers <= 0:
        raise RuntimeError("loaded vLLM model has no collectible attention layers")

    sampling = SamplingParams(max_tokens=args.max_tokens, temperature=0.0)
    for index, prompt in enumerate(prompts, start=1):
        print(f"[naim-vllm-calibrator] prompt {index}/{len(prompts)}", flush=True)
        _enable_layer_collection(model)
        runner.calculate_kv_scales = True
        llm.generate([prompt], sampling)

    _export_scales(model, Path(args.output_dir), prompts, args.model)


if __name__ == "__main__":
    main()

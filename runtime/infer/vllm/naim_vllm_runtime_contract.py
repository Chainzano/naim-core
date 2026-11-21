#!/usr/bin/env python3
"""Validate the upstream vLLM interfaces used by the NAIM runtime."""

from __future__ import annotations

import argparse
import importlib.metadata
import inspect


REQUIRED_SERVE_OPTIONS = {
    "--attention-backend",
    "--distributed-executor-backend",
    "--enable-auto-tool-choice",
    "--enable-flashinfer-autotune",
    "--gdn-prefill-backend",
    "--gpu-memory-utilization",
    "--kv-cache-dtype",
    "--kv-cache-memory-bytes",
    "--language-model-only",
    "--max-model-len",
    "--max-num-seqs",
    "--moe-backend",
    "--pipeline-parallel-size",
    "--quantization",
    "--quantization-config",
    "--reasoning-parser",
    "--served-model-name",
    "--tensor-parallel-size",
    "--tokenizer-mode",
    "--tool-call-parser",
    "--trust-remote-code",
}

REQUIRED_TURBOQUANT_PRESETS = {
    "turboquant_k8v4",
    "turboquant_4bit_nc",
    "turboquant_k3v4_nc",
    "turboquant_3bit_nc",
}


def _require_version(distribution: str, expected: str) -> None:
    installed = importlib.metadata.version(distribution).split("+", 1)[0]
    if installed != expected:
        raise RuntimeError(
            f"{distribution} version mismatch: expected {expected}, got {installed}"
        )


def _serve_options() -> set[str]:
    import vllm.platforms
    from vllm.platforms.cpu import CpuPlatform

    # Docker dependency builds do not expose an accelerator device. Force the
    # parser-only contract check onto the CPU platform so vLLM can construct
    # default CLI values without probing a device. Runtime execution still
    # uses automatic platform detection.
    vllm.platforms._current_platform = CpuPlatform()

    try:
        # The CUDA image uses a vLLM development build with the parser here.
        from vllm.entrypoints.common.cli_args import make_arg_parser
    except ModuleNotFoundError:
        # ROCm and CPU images keep vLLM 0.26.
        from vllm.entrypoints.openai.cli_args import make_arg_parser
    from vllm.utils.argparse_utils import FlexibleArgumentParser

    parser = make_arg_parser(FlexibleArgumentParser())
    return {
        option
        for action in parser._actions
        for option in action.option_strings
    }


def _require_parameters(callable_object, required: set[str]) -> None:
    available = set(inspect.signature(callable_object).parameters)
    missing = required - available
    if missing:
        raise RuntimeError(
            f"{callable_object.__module__}.{callable_object.__name__} "
            f"is missing parameters: {', '.join(sorted(missing))}"
        )


def _validate_runtime_interfaces() -> bool:
    """Validate the interfaces and return True if KV scale calculation exists.

    vLLM 0.26 calculates FP8 KV cache scales at run time. Later vLLM releases
    removed this function. Then the plane settings calculate_kv_scales and
    vllm_fp8_scale_policy are not available, and vLLM stops at start with an
    unknown argument or the NAIM scale hook stops with an import error.
    """
    options = _serve_options()
    missing_options = REQUIRED_SERVE_OPTIONS - options
    if missing_options:
        raise RuntimeError(
            "vLLM serve parser is missing NAIM options: "
            + ", ".join(sorted(missing_options))
        )

    from vllm.model_executor.layers.attention.attention import Attention
    from vllm.model_executor.layers.attention.mla_attention import MLAAttention
    from vllm.model_executor.layers.fused_moe.fused_moe import (
        fused_experts_impl,
        get_config_file_name,
        get_default_config,
    )
    from vllm.model_executor.layers.quantization.kv_cache import BaseKVCacheMethod
    from vllm.model_executor.layers.quantization.turboquant.config import (
        TurboQuantConfig,
    )
    from vllm.model_executor.model_loader import weight_utils
    from vllm.model_executor.models.config import (
        HybridAttentionMambaModelConfig,
        MambaModelConfig,
    )

    for name in (
        "safetensors_weights_iterator",
        "multi_thread_safetensors_weights_iterator",
        "runai_safetensors_weights_iterator",
        "fastsafetensors_weights_iterator",
    ):
        if not callable(getattr(weight_utils, name, None)):
            raise RuntimeError(f"vLLM weight iterator is missing: {name}")

    kv_scale_calculation = "--calculate-kv-scales" in options
    hooks = [
        (BaseKVCacheMethod, "process_weights_after_loading"),
        (HybridAttentionMambaModelConfig, "verify_and_update_config"),
        (MambaModelConfig, "verify_and_update_config"),
    ]
    if kv_scale_calculation:
        hooks += [(Attention, "calc_kv_scales"), (MLAAttention, "calc_kv_scales")]
    for owner, name in hooks:
        if not callable(getattr(owner, name, None)):
            raise RuntimeError(f"vLLM runtime hook is missing: {owner.__name__}.{name}")

    _require_parameters(
        get_config_file_name,
        {"E", "N", "dtype", "block_shape"},
    )
    _require_parameters(
        get_default_config,
        {"M", "E", "N", "K", "topk", "dtype", "block_shape"},
    )
    _require_parameters(
        fused_experts_impl,
        {
            "hidden_states",
            "w1",
            "w2",
            "topk_weights",
            "topk_ids",
            "use_fp8_w8a8",
            "w1_scale",
            "w2_scale",
            "block_shape",
        },
    )

    for preset in REQUIRED_TURBOQUANT_PRESETS:
        TurboQuantConfig.from_cache_dtype(preset, head_dim=128)
    return kv_scale_calculation


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--vllm-version", required=True)
    parser.add_argument("--transformers-version", required=True)
    parser.add_argument("--ray-version", required=True)
    parser.add_argument("--llguidance-version", required=True)
    args = parser.parse_args()

    for distribution, expected in (
        ("vllm", args.vllm_version),
        ("transformers", args.transformers_version),
        ("ray", args.ray_version),
        ("llguidance", args.llguidance_version),
    ):
        _require_version(distribution, expected)

    kv_scale_calculation = _validate_runtime_interfaces()
    print(
        "NAIM vLLM runtime contract is valid: "
        f"vLLM={args.vllm_version}, Transformers={args.transformers_version}, "
        f"Ray={args.ray_version}, llguidance={args.llguidance_version}, "
        f"KV scale calculation={'yes' if kv_scale_calculation else 'no'}"
    )


if __name__ == "__main__":
    main()

"""Compatibility support for TurboQuant KV cache allocation in vLLM 0.26."""

from __future__ import annotations

import os
import sys
from collections.abc import Sequence


_CACHE_DTYPE_ENV = "NAIM_VLLM_KV_CACHE_DTYPE"
_TURBOQUANT_PREFIX = "turboquant_"
_reported_fallback = False


def _log(message: str) -> None:
    print(f"[naim-vllm-turboquant] {message}", file=sys.stderr, flush=True)


def _cache_dtype_from_argv(arguments: Sequence[str]) -> str:
    for index, argument in enumerate(arguments):
        if argument.startswith("--kv-cache-dtype="):
            return argument.split("=", 1)[1].strip()
        if argument == "--kv-cache-dtype" and index + 1 < len(arguments):
            return arguments[index + 1].strip()
    return ""


def export_kv_cache_dtype(arguments: Sequence[str] | None = None) -> str:
    """Export the selected cache dtype for vLLM child processes."""

    cache_dtype = _cache_dtype_from_argv(sys.argv[1:] if arguments is None else arguments)
    if cache_dtype:
        os.environ[_CACHE_DTYPE_ENV] = cache_dtype
    return cache_dtype


def _resolve_cache_dtype(cache_dtype: str, configured_dtype: str) -> str:
    if cache_dtype != "auto":
        return cache_dtype
    if configured_dtype.startswith(_TURBOQUANT_PREFIX):
        return configured_dtype
    return cache_dtype


def install_turboquant_cache_shape_compat() -> bool:
    """Preserve the selected TurboQuant preset for TQ cache shape allocation.

    vLLM 0.26 represents TurboQuant full-attention cache specifications with
    ``KVQuantMode.NONE``. One allocation path recognizes the dedicated
    specification type. A second path converts that value to ``auto`` before it
    calls the TurboQuant backend. The backend does not accept ``auto``. This
    wrapper restores the explicit runtime preset only for that backend call.
    """

    from vllm.v1.attention.backends.turboquant_attn import (
        TurboQuantAttentionBackend,
    )

    # Later vLLM releases do not have this allocation path and do not need
    # the correction.
    original = getattr(TurboQuantAttentionBackend, "get_kv_cache_shape", None)
    if original is None:
        return False
    if getattr(original, "_naim_turboquant_cache_shape_compat", False):
        return False

    def compatible_get_kv_cache_shape(
        num_blocks: int,
        block_size: int,
        num_kv_heads: int,
        head_size: int,
        cache_dtype_str: str = "turboquant_4bit_nc",
    ) -> tuple[int, ...]:
        global _reported_fallback
        configured_dtype = os.environ.get(_CACHE_DTYPE_ENV, "").strip()
        resolved_dtype = _resolve_cache_dtype(cache_dtype_str, configured_dtype)
        if resolved_dtype != cache_dtype_str and not _reported_fallback:
            _log(
                "restored configured cache dtype for vLLM 0.26 cache allocation: "
                f"{resolved_dtype}"
            )
            _reported_fallback = True
        return original(
            num_blocks,
            block_size,
            num_kv_heads,
            head_size,
            cache_dtype_str=resolved_dtype,
        )

    setattr(
        compatible_get_kv_cache_shape,
        "_naim_turboquant_cache_shape_compat",
        True,
    )
    TurboQuantAttentionBackend.get_kv_cache_shape = staticmethod(
        compatible_get_kv_cache_shape
    )
    _log("installed vLLM 0.26 TurboQuant cache allocation compatibility")
    return True

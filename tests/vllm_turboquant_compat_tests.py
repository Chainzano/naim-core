#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import os
from pathlib import Path


module_path = (
    Path(__file__).resolve().parents[1]
    / "runtime"
    / "infer"
    / "vllm"
    / "naim_vllm_turboquant_compat.py"
)
spec = importlib.util.spec_from_file_location("naim_vllm_turboquant_compat", module_path)
assert spec is not None and spec.loader is not None
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


assert module._cache_dtype_from_argv(
    ["--model", "example", "--kv-cache-dtype", "turboquant_k8v4"]
) == "turboquant_k8v4"
assert module._cache_dtype_from_argv(
    ["--kv-cache-dtype=turboquant_4bit_nc"]
) == "turboquant_4bit_nc"
assert module._cache_dtype_from_argv(["--model", "example"]) == ""

assert (
    module._resolve_cache_dtype("auto", "turboquant_k8v4")
    == "turboquant_k8v4"
)
assert module._resolve_cache_dtype("fp8", "turboquant_k8v4") == "fp8"
assert module._resolve_cache_dtype("auto", "fp8") == "auto"

previous = os.environ.get(module._CACHE_DTYPE_ENV)
try:
    assert module.export_kv_cache_dtype(
        ["--kv-cache-dtype", "turboquant_k3v4_nc"]
    ) == "turboquant_k3v4_nc"
    assert os.environ[module._CACHE_DTYPE_ENV] == "turboquant_k3v4_nc"
finally:
    if previous is None:
        os.environ.pop(module._CACHE_DTYPE_ENV, None)
    else:
        os.environ[module._CACHE_DTYPE_ENV] = previous


def _install_with_backend(backend_class: type) -> bool:
    import sys
    import types

    names = (
        "vllm",
        "vllm.v1",
        "vllm.v1.attention",
        "vllm.v1.attention.backends",
        "vllm.v1.attention.backends.turboquant_attn",
    )
    saved = {name: sys.modules.get(name) for name in names}
    try:
        for name in names:
            sys.modules[name] = types.ModuleType(name)
        sys.modules[names[-1]].TurboQuantAttentionBackend = backend_class
        return module.install_turboquant_cache_shape_compat()
    finally:
        for name, value in saved.items():
            if value is None:
                sys.modules.pop(name, None)
            else:
                sys.modules[name] = value


class _BackendWithoutCacheShape:
    pass


# A vLLM release without the 0.26 allocation path needs no correction.
assert _install_with_backend(_BackendWithoutCacheShape) is False


class _BackendWithCacheShape:
    @staticmethod
    def get_kv_cache_shape(num_blocks, block_size, num_kv_heads, head_size,
                           cache_dtype_str="turboquant_4bit_nc"):
        return (num_blocks, block_size, num_kv_heads, head_size, cache_dtype_str)


assert _install_with_backend(_BackendWithCacheShape) is True
assert _install_with_backend(_BackendWithCacheShape) is False

print("vLLM TurboQuant compatibility tests passed")

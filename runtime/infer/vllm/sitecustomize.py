"""Install NAIM vLLM runtime hooks in every Python process."""

from __future__ import annotations

import os
import sys


def _log(message: str) -> None:
    print(f"[naim-vllm-sitecustomize] {message}", file=sys.stderr, flush=True)


try:
    from naim_transformers_compat import install_tokenizers_backend_compat

    if install_tokenizers_backend_compat():
        _log("installed TokenizersBackend compatibility for Transformers 4")
except Exception as exc:
    _log(f"Transformers tokenizer compatibility installation failed: {exc}")
    raise


try:
    from naim_vllm_language_model_only import (
        install_language_model_only_weight_filter,
    )

    if install_language_model_only_weight_filter():
        _log("installed language-model-only checkpoint compatibility")
except Exception as exc:
    _log(f"language-model-only checkpoint compatibility failed: {exc}")
    raise


try:
    from naim_vllm_turboquant_compat import (
        export_kv_cache_dtype,
        install_turboquant_cache_shape_compat,
    )

    export_kv_cache_dtype()
    if install_turboquant_cache_shape_compat():
        _log("installed TurboQuant cache allocation compatibility")
except Exception as exc:
    _log(f"TurboQuant cache allocation compatibility failed: {exc}")
    raise


try:
    from naim_vllm_inkling_json_whitespace import (
        MAX_WHITESPACE,
        install_inkling_json_whitespace_limit,
    )

    if install_inkling_json_whitespace_limit():
        _log(f"installed Inkling 2 JSON whitespace limit: {MAX_WHITESPACE}")
except Exception as exc:
    # vLLM can operate without this limit. Other vLLM versions do not support
    # it, so this error does not stop the next hook.
    _log(f"warning: Inkling 2 JSON whitespace limit is not installed: {exc!r}")


if os.environ.get("NAIM_VLLM_FP8_SCALE_POLICY", "disabled").strip() != "disabled":
    try:
        from naim_vllm_entrypoint import _install_fp8_scale_hook

        _install_fp8_scale_hook()
    except Exception as exc:
        _log(f"FP8 scale hook installation failed: {exc}")
        raise


try:
    from naim_vllm_inkling_thinking_blocks import (
        MAX_THINKING_BLOCKS,
        install_inkling_thinking_block_limit,
    )

    if install_inkling_thinking_block_limit():
        _log(f"installed Inkling 2 thinking block limit: {MAX_THINKING_BLOCKS}")
except Exception as exc:
    # vLLM can operate without this limit, and other vLLM versions do not
    # support it. Thus this error does not stop the engine start.
    _log(f"warning: Inkling 2 thinking block limit is not installed: {exc!r}")

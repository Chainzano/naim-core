#!/usr/bin/env python3
"""NAIM vLLM entrypoint with optional FP8 scale artifact injection."""

from __future__ import annotations

import glob
import os
import runpy
import sys
from pathlib import Path
from typing import Callable, Iterable, Iterator, Sequence, Tuple

import torch

WeightItem = Tuple[str, torch.Tensor]
SCALE_SUFFIXES = (
    ".k_scale",
    ".v_scale",
    ".q_scale",
    ".prob_scale",
    ".kv_scale",
    ".scale",
)


def _log(message: str) -> None:
    print(f"[naim-vllm] {message}", file=sys.stderr, flush=True)


def _normalize_scale_name(name: str) -> str:
    # vLLM's Qwen3.5 runtime registers checkpoint parameters under
    # model.language_model.*, while named_modules() exposes language_model.model.*.
    # Scale artifacts are accepted only if their names match named_parameters().
    if name.startswith("language_model.model."):
        return "model.language_model." + name.removeprefix("language_model.model.")
    return name


def _collect_artifacts(path_text: str) -> list[Path]:
    if not path_text:
        return []
    path = Path(path_text)
    if path.is_file():
        return [path]
    if path.is_dir():
        return [Path(item) for item in sorted(glob.glob(str(path / "*.safetensors")))]
    return []


def _iter_scale_artifacts(paths: Sequence[Path]) -> Iterator[WeightItem]:
    from safetensors.torch import safe_open

    emitted = 0
    normalized = 0
    for artifact in paths:
        with safe_open(str(artifact), framework="pt", device="cpu") as handle:
            for key in handle.keys():
                if not key.endswith(SCALE_SUFFIXES):
                    continue
                mapped_key = _normalize_scale_name(key)
                if mapped_key != key:
                    normalized += 1
                emitted += 1
                yield mapped_key, handle.get_tensor(key)
    _log(
        "appended "
        f"{emitted} FP8 scale tensors from {len(paths)} artifact file(s)"
        f"; normalized_names={normalized}"
    )


def _validate_artifacts(paths: Sequence[Path]) -> int:
    from safetensors.torch import safe_open

    count = 0
    for artifact in paths:
        with safe_open(str(artifact), framework="pt", device="cpu") as handle:
            count += sum(1 for key in handle.keys() if key.endswith(SCALE_SUFFIXES))
    return count


def _wrap_iterator(original: Callable[..., Iterable[WeightItem]], artifacts: Sequence[Path]):
    def wrapper(*args, **kwargs) -> Iterator[WeightItem]:
        yield from original(*args, **kwargs)
        yield from _iter_scale_artifacts(artifacts)

    setattr(wrapper, "_naim_fp8_scale_hook", True)
    return wrapper


def _patch_attr(module, name: str, artifacts: Sequence[Path]) -> None:
    original = getattr(module, name, None)
    if original is None:
        return
    if getattr(original, "_naim_fp8_scale_hook", False):
        return
    setattr(module, name, _wrap_iterator(original, artifacts))
    _log(f"patched vLLM weight iterator {module.__name__}.{name}")


def _tensor_scalar(value: torch.Tensor) -> float:
    return float(value.detach().float().cpu().reshape(()).item())


def _install_required_scale_guard() -> None:
    from vllm.model_executor.layers.quantization.kv_cache import BaseKVCacheMethod

    original = BaseKVCacheMethod.process_weights_after_loading
    if getattr(original, "_naim_fp8_scale_guard", False):
        return

    def guarded(self, layer):
        if (
            hasattr(layer, "q_scale")
            and getattr(layer, "kv_cache_dtype", "") == "fp8"
            and not getattr(layer, "calculate_kv_scales", False)
        ):
            missing = [
                name
                for name in ("q_scale", "k_scale", "v_scale", "prob_scale")
                if _tensor_scalar(getattr(layer, name)) <= 0.0
            ]
            if missing:
                raise RuntimeError(
                    "FP8 scale artifact policy is required, but vLLM did not load "
                    f"{', '.join(missing)} for an attention layer"
                )
        return original(self, layer)

    setattr(guarded, "_naim_fp8_scale_guard", True)
    BaseKVCacheMethod.process_weights_after_loading = guarded
    _log("installed required FP8 scale guard")


def _install_fp8_scale_hook() -> None:
    policy = os.environ.get("NAIM_VLLM_FP8_SCALE_POLICY", "disabled").strip() or "disabled"
    artifact_path = os.environ.get("NAIM_VLLM_FP8_SCALE_ARTIFACT", "").strip()
    if policy == "disabled":
        return
    os.environ.setdefault("VLLM_ENABLE_V1_MULTIPROCESSING", "0")

    artifacts = _collect_artifacts(artifact_path)
    if not artifacts:
        message = (
            "FP8 scale artifact path is missing or has no .safetensors files: "
            f"{artifact_path or '(empty)'}"
        )
        if policy == "required":
            raise RuntimeError(message)
        _log(f"warning: {message}; continuing because policy={policy}")
        return
    try:
        scale_count = _validate_artifacts(artifacts)
    except Exception as exc:
        message = f"FP8 scale artifact validation failed: {exc}"
        if policy == "required":
            raise RuntimeError(message) from exc
        _log(f"warning: {message}; continuing because policy={policy}")
        return
    if scale_count == 0:
        message = f"FP8 scale artifacts contain no supported scale tensors: {artifact_path}"
        if policy == "required":
            raise RuntimeError(message)
        _log(f"warning: {message}; continuing because policy={policy}")
        return

    import vllm.model_executor.model_loader.weight_utils as weight_utils

    iterator_names = (
        "safetensors_weights_iterator",
        "multi_thread_safetensors_weights_iterator",
        "runai_safetensors_weights_iterator",
        "fastsafetensors_weights_iterator",
    )
    for name in iterator_names:
        _patch_attr(weight_utils, name, artifacts)

    try:
        import vllm.model_executor.model_loader.default_loader as default_loader

        for name in iterator_names:
            _patch_attr(default_loader, name, artifacts)
    except Exception as exc:  # pragma: no cover - depends on vLLM build extras.
        _log(f"warning: could not patch default_loader iterator aliases: {exc}")

    if policy == "required":
        _install_required_scale_guard()

    _log(f"FP8 scale artifact hook enabled with policy={policy}, tensors={scale_count}")


def main() -> None:
    from naim_vllm_language_model_only import (
        install_language_model_only_weight_filter,
    )
    from naim_vllm_turboquant_compat import (
        export_kv_cache_dtype,
        install_turboquant_cache_shape_compat,
    )

    export_kv_cache_dtype()
    install_language_model_only_weight_filter()
    install_turboquant_cache_shape_compat()
    _install_fp8_scale_hook()
    runpy.run_module("vllm.entrypoints.openai.api_server", run_name="__main__")


if __name__ == "__main__":
    main()

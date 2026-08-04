"""Compatibility support for vLLM language-model-only checkpoint loading."""

from __future__ import annotations

import sys
from collections.abc import Iterable, Iterator
from typing import Any


def _log(message: str) -> None:
    print(f"[naim-vllm-language-model-only] {message}", file=sys.stderr, flush=True)


def _path_contains_tower(weight_name: str, tower_name: str) -> bool:
    weight_parts = tuple(part for part in weight_name.split(".") if part)
    tower_parts = tuple(part for part in tower_name.split(".") if part)
    if not tower_parts or len(tower_parts) > len(weight_parts):
        return False
    width = len(tower_parts)
    return any(
        weight_parts[index : index + width] == tower_parts
        for index in range(len(weight_parts) - width + 1)
    )


def _language_model_only_tower_names(model_config: Any, model: Any) -> tuple[str, ...]:
    multimodal_config = getattr(model_config, "multimodal_config", None)
    if not getattr(multimodal_config, "language_model_only", False):
        return ()

    names = {
        str(name).strip(".")
        for name in getattr(model, "_tower_model_names", ())
        if str(name).strip(".")
    }

    # vLLM replaces disabled tower modules with unregistered StageMissingLayer
    # objects. Include these direct attributes when a model does not expose
    # _tower_model_names or exposes only a subset of its towers.
    for attribute_name, value in vars(model).items():
        stage_name = getattr(value, "stage_name", "")
        if isinstance(stage_name, str) and stage_name.endswith("_tower"):
            names.add(attribute_name.strip("."))

    return tuple(sorted(names))


def _filter_tower_weights(
    weights: Iterable[tuple[str, Any]],
    tower_names: tuple[str, ...],
) -> Iterator[tuple[str, Any]]:
    for name, tensor in weights:
        if any(_path_contains_tower(name, tower_name) for tower_name in tower_names):
            continue
        yield name, tensor


def install_language_model_only_weight_filter() -> bool:
    """Skip disabled tower tensors before vLLM maps checkpoint weight names."""

    from vllm.model_executor.model_loader.default_loader import DefaultModelLoader

    original = DefaultModelLoader.get_all_weights
    if getattr(original, "_naim_language_model_only_filter", False):
        return False

    def filtered(self, model_config, model):
        tower_names = _language_model_only_tower_names(model_config, model)
        weights = original(self, model_config, model)
        if not tower_names:
            yield from weights
            return

        skipped = 0
        for name, tensor in weights:
            if any(
                _path_contains_tower(name, tower_name)
                for tower_name in tower_names
            ):
                skipped += 1
                continue
            yield name, tensor
        _log(
            "skipped "
            f"{skipped} disabled tower tensors for --language-model-only; "
            f"tower_paths={','.join(tower_names)}"
        )

    setattr(filtered, "_naim_language_model_only_filter", True)
    DefaultModelLoader.get_all_weights = filtered
    _log("installed disabled tower weight filter")
    return True

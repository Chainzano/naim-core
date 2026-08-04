#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
from pathlib import Path


module_path = (
    Path(__file__).resolve().parents[1]
    / "runtime"
    / "infer"
    / "vllm"
    / "naim_vllm_language_model_only.py"
)
spec = importlib.util.spec_from_file_location(
    "naim_vllm_language_model_only", module_path
)
assert spec is not None and spec.loader is not None
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class MultimodalConfig:
    language_model_only = True


class ModelConfig:
    multimodal_config = MultimodalConfig()


class MissingTower:
    stage_name = "vision_tower"


class Model:
    _tower_model_names = ["visual"]

    def __init__(self):
        self.audio_encoder = MissingTower()


tower_names = module._language_model_only_tower_names(ModelConfig(), Model())
assert tower_names == ("audio_encoder", "visual"), tower_names

weights = [
    ("model.language_model.visual.blocks.0.weight", 1),
    ("model.visual.blocks.0.weight", 2),
    ("audio_encoder.layers.0.weight", 3),
    ("model.layers.0.weight", 4),
    ("model.visual_projection.weight", 5),
]
filtered = list(module._filter_tower_weights(weights, tower_names))
assert filtered == [
    ("model.layers.0.weight", 4),
    ("model.visual_projection.weight", 5),
], filtered

ModelConfig.multimodal_config.language_model_only = False
assert module._language_model_only_tower_names(ModelConfig(), Model()) == ()

print("vLLM language-model-only weight filter tests passed")

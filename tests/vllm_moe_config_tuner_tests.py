#!/usr/bin/env python3
"""Contract tests for the NAIM vLLM MoE configuration tuner."""

from __future__ import annotations

import argparse
import importlib.util
import json
import sys
import tempfile
import types
import unittest
from pathlib import Path


REPO_ROOT = Path(__file__).resolve().parents[1]
TUNER_PATH = REPO_ROOT / "runtime/infer/vllm/naim_vllm_moe_config_tuner.py"


def _load_tuner():
    spec = importlib.util.spec_from_file_location("naim_vllm_moe_config_tuner", TUNER_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load tuner from {TUNER_PATH}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class VllmMoeConfigTunerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tuner = _load_tuner()

    def test_nested_text_and_block_quantization_metadata_are_used(self) -> None:
        config = {
            "text_config": {
                "hidden_size": 2048,
                "moe_intermediate_size": 512,
                "num_experts": 256,
                "num_experts_per_tok": 8,
            },
            "quantization_config": {
                "quant_method": "fp8",
                "weight_block_size": [128, 128],
            },
        }
        with tempfile.TemporaryDirectory() as temporary_directory:
            model_path = Path(temporary_directory)
            (model_path / "config.json").write_text(json.dumps(config), encoding="utf-8")
            args = argparse.Namespace(
                model_path=str(model_path),
                experts=None,
                top_k=None,
                hidden_size=None,
                w1_n=None,
                w2_n=None,
            )
            self.assertEqual(
                self.tuner._resolve_moe_shape(args),
                (256, 8, 2048, 1024, 512, [128, 128]),
            )

    def test_invalid_block_shape_is_rejected(self) -> None:
        with self.assertRaisesRegex(ValueError, "two positive integers"):
            self.tuner._resolve_block_shape(
                {"quantization_config": {"weight_block_size": [128, 0]}}
            )

    def test_candidate_space_is_compatible_with_quantization_blocks(self) -> None:
        candidates = self.tuner._make_candidates(64, [128, 128])
        self.assertTrue(candidates)
        self.assertTrue(
            all(
                config["BLOCK_SIZE_N"] % 128 == 0
                and config["BLOCK_SIZE_K"] % 128 == 0
                for config in candidates
            )
        )
        self.assertLess(len(candidates), len(self.tuner._make_candidates(64)))

    def test_block_scale_shapes_match_vllm_weight_layout(self) -> None:
        self.assertEqual(
            self.tuner._block_scale_shape((256, 1024, 2048), [128, 128]),
            (256, 8, 16),
        )
        self.assertEqual(
            self.tuner._block_scale_shape((256, 2048, 512), [128, 128]),
            (256, 16, 4),
        )
        self.assertEqual(self.tuner._block_scale_shape((256, 1024, 2048), None), (256,))

    def test_candidate_must_clear_minimum_improvement(self) -> None:
        self.assertFalse(self.tuner._is_meaningful_improvement(9.95, 10.0, 0.01))
        self.assertTrue(self.tuner._is_meaningful_improvement(9.89, 10.0, 0.01))

    def test_confirmation_rejects_a_search_result_inside_noise_threshold(self) -> None:
        class FakeWeight:
            def size(self, dimension):
                return (256, 1024, 2048)[dimension]

        default_config = {"BLOCK_SIZE_M": 16}
        candidate_config = {"BLOCK_SIZE_M": 32}
        scores = iter((10.0, 5.0, 10.0, 9.95, 9.95, 10.0))
        original_default = self.tuner._default_config
        original_candidates = self.tuner._make_candidates
        original_time = self.tuner._time_config
        try:
            self.tuner._default_config = lambda *args: default_config
            self.tuner._make_candidates = lambda *args: [candidate_config]

            def fake_time(**kwargs):
                score = next(scores)
                return score, {"median_ms": score}

            self.tuner._time_config = fake_time
            selected, report = self.tuner._tune_batch_size(
                batch_size=1,
                hidden_size=2048,
                experts=256,
                top_k=8,
                w1=FakeWeight(),
                w2=FakeWeight(),
                w1_scale=None,
                w2_scale=None,
                block_shape=[128, 128],
                dtype="fp8_w8a8",
                minimum_improvement_ratio=0.01,
                warmup=1,
                iterations=1,
                device=None,
            )
        finally:
            self.tuner._default_config = original_default
            self.tuner._make_candidates = original_candidates
            self.tuner._time_config = original_time

        self.assertEqual(selected, default_config)
        self.assertEqual(report["selection_validation"]["status"], "candidate_rejected")
        self.assertEqual(report["selected_speedup"], 1.0)

    def test_config_filename_comes_from_vllm_resolver(self) -> None:
        module_names = [
            "vllm",
            "vllm.model_executor",
            "vllm.model_executor.layers",
            "vllm.model_executor.layers.fused_moe",
            "vllm.model_executor.layers.fused_moe.fused_moe",
        ]
        previous = {name: sys.modules.get(name) for name in module_names}
        try:
            for name in module_names:
                sys.modules[name] = types.ModuleType(name)
            resolver_module = sys.modules[module_names[-1]]

            def resolver(experts, width, dtype, block_shape):
                return f"official-{experts}-{width}-{dtype}-{block_shape}.json"

            resolver_module.get_config_file_name = resolver
            self.assertEqual(
                self.tuner._config_file_name(256, 512, "fp8_w8a8", [128, 128]),
                "official-256-512-fp8_w8a8-[128, 128].json",
            )
        finally:
            for name, module in previous.items():
                if module is None:
                    sys.modules.pop(name, None)
                else:
                    sys.modules[name] = module


if __name__ == "__main__":
    unittest.main()

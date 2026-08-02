#!/usr/bin/env python3
"""Tune vLLM Triton Fused-MoE configs for a concrete NAIM host."""

from __future__ import annotations

import argparse
import json
import math
import os
import statistics
import sys
from itertools import product
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    import torch


DEFAULT_BATCH_SIZES = [
    1,
    2,
    4,
    8,
    16,
    24,
    32,
    48,
    64,
    96,
    128,
    192,
    256,
    384,
    512,
    768,
    1024,
    1536,
    2048,
]
DEFAULT_MINIMUM_IMPROVEMENT_PERCENT = 1.0


def _log(message: str) -> None:
    print(f"[naim-vllm-moe-tuner] {message}", flush=True)


def _parse_int_list(value: str) -> list[int]:
    result = [int(part.strip()) for part in value.split(",") if part.strip()]
    if not result:
        raise argparse.ArgumentTypeError("expected at least one integer")
    return result


def _config_file_name(
    experts: int,
    w2_n: int,
    dtype: str,
    block_shape: list[int] | None,
) -> str:
    # Use vLLM's resolver. Its selectors can change between vLLM releases.
    from vllm.model_executor.layers.fused_moe.fused_moe import get_config_file_name

    return get_config_file_name(experts, w2_n, dtype, block_shape)


def _optional_positive_int(value: object, *keys: str) -> int | None:
    if not isinstance(value, dict):
        return None
    for key in keys:
        candidate = value.get(key)
        if isinstance(candidate, bool):
            continue
        if isinstance(candidate, int) and candidate > 0:
            return candidate
        if isinstance(candidate, str):
            try:
                parsed = int(candidate)
            except ValueError:
                continue
            if parsed > 0:
                return parsed
    return None


def _load_model_config(model_path: str | None) -> dict[str, object]:
    if not model_path:
        return {}
    root = Path(model_path)
    config_path = root / "config.json" if root.is_dir() else root.parent / "config.json"
    if not config_path.exists():
        raise FileNotFoundError(f"model config.json was not found near {model_path}")
    with config_path.open("r", encoding="utf-8") as handle:
        value = json.load(handle)
    if not isinstance(value, dict):
        raise ValueError(f"model config is not a JSON object: {config_path}")
    _log(f"loaded model config: {config_path}")
    return value


def _model_text_config(config: dict[str, object]) -> dict[str, object]:
    text_config = config.get("text_config")
    return text_config if isinstance(text_config, dict) else config


def _resolve_block_shape(config: dict[str, object]) -> list[int] | None:
    quantization_config = config.get("quantization_config")
    if not isinstance(quantization_config, dict):
        quantization_config = _model_text_config(config).get("quantization_config")
    if not isinstance(quantization_config, dict):
        return None
    value = quantization_config.get("weight_block_size")
    if value is None:
        return None
    if (
        not isinstance(value, list)
        or len(value) != 2
        or any(isinstance(item, bool) or not isinstance(item, int) or item <= 0 for item in value)
    ):
        raise ValueError("quantization_config.weight_block_size must contain two positive integers")
    return list(value)


def _resolve_moe_shape(
    args: argparse.Namespace,
) -> tuple[int, int, int, int, int, list[int] | None]:
    config = _load_model_config(args.model_path)
    model_config = _model_text_config(config)
    experts = args.experts or _optional_positive_int(
        model_config,
        "num_experts",
        "n_routed_experts",
        "moe_num_experts",
    ) or 256
    top_k = args.top_k or _optional_positive_int(
        model_config,
        "num_experts_per_tok",
        "num_experts_per_token",
        "moe_top_k",
        "top_k",
    ) or 8
    hidden_size = (
        args.hidden_size
        or _optional_positive_int(model_config, "hidden_size", "n_embd")
        or 2048
    )
    moe_intermediate_size = _optional_positive_int(
        model_config,
        "moe_intermediate_size",
        "moe_ffn_hidden_size",
        "intermediate_size",
    )
    w2_n = args.w2_n or moe_intermediate_size or 512
    w1_n = args.w1_n or (moe_intermediate_size * 2 if moe_intermediate_size else 1024)
    return experts, top_k, hidden_size, w1_n, w2_n, _resolve_block_shape(config)


def _make_candidates(
    batch_size: int,
    block_shape: list[int] | None = None,
) -> list[dict[str, int]]:
    if batch_size <= 32:
        block_m_values = [16, 32]
        block_n_values = [64, 128]
        block_k_values = [128, 256]
        group_m_values = [1]
        warps_values = [4, 8]
        stages_values = [3, 4, 5]
    elif batch_size <= 128:
        block_m_values = [16, 32, 64]
        block_n_values = [64, 128, 256]
        block_k_values = [128, 256]
        group_m_values = [1, 8]
        warps_values = [4, 8]
        stages_values = [3, 4]
    else:
        block_m_values = [32, 64, 128]
        block_n_values = [64, 128, 256]
        block_k_values = [128, 256]
        group_m_values = [1, 8]
        warps_values = [4, 8]
        stages_values = [3, 4]

    candidates: list[dict[str, int]] = []
    for block_m, block_n, block_k, group_m, warps, stages in product(
        block_m_values,
        block_n_values,
        block_k_values,
        group_m_values,
        warps_values,
        stages_values,
    ):
        candidates.append(
            {
                "BLOCK_SIZE_M": block_m,
                "BLOCK_SIZE_N": block_n,
                "BLOCK_SIZE_K": block_k,
                "GROUP_SIZE_M": group_m,
                "num_warps": warps,
                "num_stages": stages,
            }
        )
    if block_shape is None:
        return candidates
    block_n, block_k = block_shape
    return [
        config
        for config in candidates
        if config["BLOCK_SIZE_N"] % block_n == 0
        and config["BLOCK_SIZE_K"] % block_k == 0
    ]


def _default_config(
    batch_size: int,
    experts: int,
    w1_n: int,
    hidden_size: int,
    top_k: int,
    dtype: str,
    block_shape: list[int] | None,
) -> dict[str, int]:
    from vllm.model_executor.layers.fused_moe.fused_moe import get_default_config

    return get_default_config(
        batch_size,
        experts,
        w1_n,
        hidden_size,
        top_k,
        dtype,
        block_shape,
    )


def _is_meaningful_improvement(
    candidate_score: float,
    selected_score: float,
    minimum_improvement_ratio: float,
) -> bool:
    return candidate_score < selected_score * (1.0 - minimum_improvement_ratio)


def _make_fp8_tensor(
    shape: tuple[int, ...],
    device: torch.device,
    seed: int,
) -> torch.Tensor:
    generator = torch.Generator(device=device)
    generator.manual_seed(seed)
    source = torch.randn(shape, device=device, dtype=torch.bfloat16, generator=generator)
    return source.clamp(min=-2.0, max=2.0).to(torch.float8_e4m3fn)


def _block_scale_shape(
    weight_shape: tuple[int, int, int],
    block_shape: list[int] | None,
) -> tuple[int, ...]:
    experts, output_size, input_size = weight_shape
    if block_shape is None:
        return (experts,)
    block_n, block_k = block_shape
    return (
        experts,
        math.ceil(output_size / block_n),
        math.ceil(input_size / block_k),
    )


def _make_weight_scale(
    weight_shape: tuple[int, int, int],
    block_shape: list[int] | None,
    device: torch.device,
    seed: int,
) -> torch.Tensor:
    shape = _block_scale_shape(weight_shape, block_shape)
    if block_shape is None:
        return torch.ones(shape, device=device, dtype=torch.float32)
    generator = torch.Generator(device=device)
    generator.manual_seed(seed)
    return (
        torch.rand(shape, device=device, dtype=torch.float32, generator=generator)
        * 1e-2
    )


def _make_topk(
    batch_size: int,
    experts: int,
    top_k: int,
    device: torch.device,
) -> tuple[torch.Tensor, torch.Tensor]:
    scores = torch.randn((batch_size, experts), device=device, dtype=torch.float32)
    values, ids = torch.topk(scores, k=top_k, dim=-1)
    weights = torch.softmax(values, dim=-1).to(torch.float32)
    return weights.contiguous(), ids.to(torch.int64).contiguous()


def _percentile(values: list[float], percent: float) -> float:
    if not values:
        return math.inf
    ordered = sorted(values)
    index = min(len(ordered) - 1, max(0, math.ceil((percent / 100.0) * len(ordered)) - 1))
    return ordered[index]


def _time_config(
    *,
    config: dict[str, int],
    batch_size: int,
    hidden_size: int,
    experts: int,
    top_k: int,
    w1: torch.Tensor,
    w2: torch.Tensor,
    w1_scale: torch.Tensor,
    w2_scale: torch.Tensor,
    block_shape: list[int] | None,
    warmup: int,
    iterations: int,
    device: torch.device,
) -> tuple[float, dict[str, float]]:
    from vllm.model_executor.layers.fused_moe import override_config
    from vllm.model_executor.layers.fused_moe.fused_moe import fused_experts_impl

    hidden = torch.randn((batch_size, hidden_size), device=device, dtype=torch.bfloat16)
    topk_weights, topk_ids = _make_topk(batch_size, experts, top_k, device)

    def run_once() -> torch.Tensor:
        with override_config(config):
            return fused_experts_impl(
                hidden,
                w1,
                w2,
                topk_weights,
                topk_ids,
                activation="silu",
                apply_router_weight_on_input=False,
                use_fp8_w8a8=True,
                w1_scale=w1_scale,
                w2_scale=w2_scale,
                block_shape=block_shape,
            )

    for _ in range(warmup):
        run_once()
    torch.cuda.synchronize()

    samples: list[float] = []
    for _ in range(iterations):
        start = torch.cuda.Event(enable_timing=True)
        end = torch.cuda.Event(enable_timing=True)
        start.record()
        out = run_once()
        end.record()
        torch.cuda.synchronize()
        if not torch.isfinite(out).all():
            raise RuntimeError("kernel output contains non-finite values")
        samples.append(float(start.elapsed_time(end)))

    score = _percentile(samples, 50.0)
    stats = {
        "median_ms": score,
        "mean_ms": statistics.fmean(samples),
        "p90_ms": _percentile(samples, 90.0),
        "min_ms": min(samples),
        "max_ms": max(samples),
    }
    return score, stats


def _tune_batch_size(
    *,
    batch_size: int,
    hidden_size: int,
    experts: int,
    top_k: int,
    w1: torch.Tensor,
    w2: torch.Tensor,
    w1_scale: torch.Tensor,
    w2_scale: torch.Tensor,
    block_shape: list[int] | None,
    dtype: str,
    minimum_improvement_ratio: float,
    warmup: int,
    iterations: int,
    device: torch.device,
) -> tuple[dict[str, int], dict[str, object]]:
    best_config: dict[str, int] | None = None
    best_score = math.inf
    attempts: list[dict[str, object]] = []
    default_config = _default_config(
        batch_size,
        experts,
        w1.size(1),
        hidden_size,
        top_k,
        dtype,
        block_shape,
    )
    candidates = [default_config, *_make_candidates(batch_size, block_shape)]
    unique_candidates: list[dict[str, int]] = []
    seen_candidates: set[tuple[tuple[str, int], ...]] = set()
    for config in candidates:
        key = tuple(sorted(config.items()))
        if key not in seen_candidates:
            seen_candidates.add(key)
            unique_candidates.append(config)
    candidates = unique_candidates
    if not candidates:
        raise RuntimeError(
            f"no candidate configs match block_shape={block_shape} for M={batch_size}"
        )
    _log(f"M={batch_size}: testing {len(candidates)} candidate configs")

    default_score: float | None = None
    for index, config in enumerate(candidates):
        try:
            score, stats = _time_config(
                config=config,
                batch_size=batch_size,
                hidden_size=hidden_size,
                experts=experts,
                top_k=top_k,
                w1=w1,
                w2=w2,
                w1_scale=w1_scale,
                w2_scale=w2_scale,
                block_shape=block_shape,
                warmup=warmup,
                iterations=iterations,
                device=device,
            )
            source = "default" if index == 0 else "candidate"
            attempts.append({"config": config, "source": source, "stats": stats})
            if index == 0:
                default_score = score
            if best_config is None or _is_meaningful_improvement(
                score,
                best_score,
                minimum_improvement_ratio,
            ):
                best_score = score
                best_config = config
        except Exception as exc:
            attempts.append(
                {
                    "config": config,
                    "source": "default" if index == 0 else "candidate",
                    "error": str(exc),
                }
            )

    if best_config is None:
        raise RuntimeError(f"no valid MoE config found for M={batch_size}")

    search_best_config = best_config
    search_best_score = best_score
    selection_validation: dict[str, object] = {"status": "default_selected"}
    if best_config != default_config:
        confirmation_scores: dict[str, list[float]] = {
            "default": [],
            "candidate": [],
        }
        confirmation_stats: list[dict[str, object]] = []
        for round_number, ordered_configs in enumerate(
            (
                (("default", default_config), ("candidate", best_config)),
                (("candidate", best_config), ("default", default_config)),
            ),
            start=1,
        ):
            for source, config in ordered_configs:
                score, stats = _time_config(
                    config=config,
                    batch_size=batch_size,
                    hidden_size=hidden_size,
                    experts=experts,
                    top_k=top_k,
                    w1=w1,
                    w2=w2,
                    w1_scale=w1_scale,
                    w2_scale=w2_scale,
                    block_shape=block_shape,
                    warmup=warmup,
                    iterations=iterations,
                    device=device,
                )
                confirmation_scores[source].append(score)
                confirmation_stats.append(
                    {
                        "round": round_number,
                        "source": source,
                        "stats": stats,
                    }
                )
        confirmed_default_score = statistics.median(confirmation_scores["default"])
        confirmed_candidate_score = statistics.median(confirmation_scores["candidate"])
        candidate_accepted = _is_meaningful_improvement(
            confirmed_candidate_score,
            confirmed_default_score,
            minimum_improvement_ratio,
        )
        if candidate_accepted:
            best_score = confirmed_candidate_score
            default_score = confirmed_default_score
        else:
            best_config = default_config
            best_score = confirmed_default_score
            default_score = confirmed_default_score
        selection_validation = {
            "status": "candidate_accepted" if candidate_accepted else "candidate_rejected",
            "default_median_ms": confirmed_default_score,
            "candidate_median_ms": confirmed_candidate_score,
            "candidate_speedup": confirmed_default_score / confirmed_candidate_score,
            "rounds": confirmation_stats,
        }

    report = {
        "batch_size": batch_size,
        "best_config": best_config,
        "best_median_ms": best_score,
        "default_config": default_config,
        "default_median_ms": default_score,
        "search_best_config": search_best_config,
        "search_best_median_ms": search_best_score,
        "selected_speedup": (
            default_score / best_score if default_score is not None else None
        ),
        "selection_validation": selection_validation,
        "attempts": attempts,
    }
    _log(f"M={batch_size}: best median {best_score:.4f} ms {best_config}")
    return best_config, report


def main() -> None:
    global torch
    import torch as torch_module

    torch = torch_module
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output-dir", required=True)
    parser.add_argument("--model-path")
    parser.add_argument("--experts", type=int)
    parser.add_argument("--top-k", type=int)
    parser.add_argument("--hidden-size", type=int)
    parser.add_argument("--w1-n", type=int)
    parser.add_argument("--w2-n", type=int)
    parser.add_argument("--dtype", default="fp8_w8a8")
    parser.add_argument("--batch-sizes", type=_parse_int_list, default=DEFAULT_BATCH_SIZES)
    parser.add_argument("--warmup", type=int, default=2)
    parser.add_argument("--iterations", type=int, default=5)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument(
        "--minimum-improvement-percent",
        type=float,
        default=DEFAULT_MINIMUM_IMPROVEMENT_PERCENT,
    )
    args = parser.parse_args()

    if not torch.cuda.is_available():
        raise RuntimeError("CUDA is required for MoE tuning")
    if args.dtype != "fp8_w8a8":
        raise RuntimeError("this tuner currently supports dtype=fp8_w8a8 only")
    if not 0.0 <= args.minimum_improvement_percent < 100.0:
        raise RuntimeError("minimum improvement percent must be in the range [0, 100)")
    minimum_improvement_ratio = args.minimum_improvement_percent / 100.0

    torch.manual_seed(args.seed)
    device = torch.device("cuda")
    from vllm.platforms import current_platform

    device_name = current_platform.get_device_name().replace(" ", "_")
    output_dir = Path(args.output_dir)
    output_dir.mkdir(parents=True, exist_ok=True)
    experts, top_k, hidden_size, w1_n, w2_n, block_shape = _resolve_moe_shape(args)

    _log(
        "tuning "
        f"device={device_name} experts={experts} top_k={top_k} "
        f"hidden={hidden_size} w1_n={w1_n} w2_n={w2_n} "
        f"block_shape={block_shape}"
    )
    w1_shape = (experts, w1_n, hidden_size)
    w2_shape = (experts, hidden_size, w2_n)
    w1 = _make_fp8_tensor(w1_shape, device, args.seed)
    w2 = _make_fp8_tensor(w2_shape, device, args.seed + 1)
    w1_scale = _make_weight_scale(w1_shape, block_shape, device, args.seed + 2)
    w2_scale = _make_weight_scale(w2_shape, block_shape, device, args.seed + 3)

    tuned: dict[str, dict[str, int]] = {}
    reports: list[dict[str, object]] = []
    for batch_size in args.batch_sizes:
        config, report = _tune_batch_size(
            batch_size=batch_size,
            hidden_size=hidden_size,
            experts=experts,
            top_k=top_k,
            w1=w1,
            w2=w2,
            w1_scale=w1_scale,
            w2_scale=w2_scale,
            block_shape=block_shape,
            dtype=args.dtype,
            minimum_improvement_ratio=minimum_improvement_ratio,
            warmup=args.warmup,
            iterations=args.iterations,
            device=device,
        )
        tuned[str(batch_size)] = config
        reports.append(report)

    config_name = _config_file_name(experts, w2_n, args.dtype, block_shape)
    config_path = output_dir / config_name
    config_path.write_text(json.dumps(tuned, indent=4, sort_keys=True) + "\n", encoding="utf-8")

    report_path = output_dir / (config_name.removesuffix(".json") + ".report.json")
    report = {
        "version": 3,
        "device_name": device_name,
        "dtype": args.dtype,
        "experts": experts,
        "top_k": top_k,
        "hidden_size": hidden_size,
        "w1_shape": [experts, w1_n, hidden_size],
        "w2_shape": [experts, hidden_size, w2_n],
        "block_shape": block_shape,
        "w1_scale_shape": list(w1_scale.shape),
        "w2_scale_shape": list(w2_scale.shape),
        "warmup": args.warmup,
        "iterations": args.iterations,
        "minimum_improvement_percent": args.minimum_improvement_percent,
        "batch_reports": reports,
    }
    report_path.write_text(json.dumps(report, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    _log(f"wrote tuned config: {config_path}")
    _log(f"wrote tuning report: {report_path}")


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        sys.exit(130)

"""Shared development scoring and deterministic training-only feature masking."""
import hashlib
import math
import re


def blank_bias(config, language="auto"):
    """Use a language setting only for an explicit, supported language hint."""
    value = str(language or "").strip().lower().replace("_", "-").split("-")[0]
    return float(config.get("ctc_blank_logit_bias_by_language", {}).get(
        value, config.get("ctc_blank_logit_bias", 0)))


def validate_options(config):
    if config.get("reader_initialization", "full") not in {"full", "body"}:
        raise ValueError("unsupported reader initialization")
    if config.get("reader_initialization") == "body" and config.get("decoder") != "subword":
        raise ValueError("reader-body initialization requires a new subword head")
    if config.get("ctc_search", "greedy") not in {"greedy", "flashlight"}:
        raise ValueError("unsupported CTC search strategy")
    weight = config.get("ctc_lm_weight", 0)
    if isinstance(weight, bool) or not isinstance(weight, (int, float)) or not math.isfinite(weight) or not 0 <= weight <= 10:
        raise ValueError("language model weight must be finite and between zero and ten")
    if config.get("ctc_lm_path") and (
            config.get("ctc_search") != "flashlight" or not weight
            or not re.fullmatch(r"[a-z]{2,3}", config.get("ctc_lm_language", ""))
            or not re.fullmatch(r"[a-f0-9]{64}", config.get("ctc_lm_sha256", ""))):
        raise ValueError("saved language model needs Flashlight, a positive weight, language and checksum")
    for key, default, maximum in [("ctc_beam_size", 16, 128), ("ctc_beam_tokens", 32, 128)]:
        value = config.get(key, default)
        if isinstance(value, bool) or not isinstance(value, int) or not 1 <= value <= maximum:
            raise ValueError(key + " must be a positive bounded integer")
    threshold = config.get("ctc_beam_threshold", 20)
    if isinstance(threshold, bool) or not isinstance(threshold, (int, float)) or not math.isfinite(threshold) or not 0 <= threshold <= 100:
        raise ValueError("CTC beam threshold must be finite and bounded")
    values = config.get("ctc_blank_logit_bias_by_language", {})
    if not isinstance(values, dict) or any(
            not isinstance(key, str) or not re.fullmatch(r"[a-z]{2,3}", key) or key in {"auto", "mul"}
            or isinstance(value, bool) or not isinstance(value, (int, float))
            or not math.isfinite(value) or not -10 <= value <= 10 for key, value in values.items()):
        raise ValueError("language blank biases need explicit language codes and bounded finite numbers")
    if not isinstance(config.get("calibrate_by_language", True), bool):
        raise ValueError("calibrate_by_language must be boolean")
    policy = config.get("checkpoint_selection", "strict")
    if not isinstance(policy, str) or policy not in {"strict", "post_calibration"}:
        raise ValueError("unknown checkpoint selection policy")
    for key, default, lo, hi in [("feature_time_mask_probability", 0, 0, 1),
            ("feature_time_mask_fraction", .05, 0, .25), ("ctc_blank_logit_bias", 0, -10, 10)]:
        value = config.get(key, default)
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not lo <= value <= hi:
            raise ValueError(key + " is outside its allowed range")
    for key, default, maximum in [("feature_time_mask_count", 2, 8), ("feature_time_mask_max_frames", 8, 64)]:
        value = config.get(key, default)
        if isinstance(value, bool) or not isinstance(value, int) or not 1 <= value <= maximum:
            raise ValueError(key + " must be a positive bounded integer")
    subsets = config.get("selection_subsets", [])
    if (not isinstance(subsets, list) or any(not isinstance(value, str) or not value for value in subsets)
            or len(set(subsets)) != len(subsets)):
        raise ValueError("selection_subsets must contain distinct subset names")


def hard_wer(measured, subsets):
    if not subsets:
        return None
    values = [measured.get(name + "_wer") for name in subsets]
    if any(value is None or not math.isfinite(value) for value in values):
        raise ValueError("a required development subset is missing")
    return sum(values) / len(values)


def sample_id(row):
    value = row.get("pcm_sha256") or row.get("sha256") or row["audio_path"]
    return int.from_bytes(hashlib.sha256(value.encode()).digest()[:8], "little") & ((1 << 63) - 1)


def mask_features(features, mask, config, identities, step):
    import torch
    probability = float(config.get("feature_time_mask_probability", 0))
    if not probability:
        return features
    if identities is None:
        raise ValueError("feature augmentation requires recording identities")
    output = features.clone()
    for index, identity in enumerate(identities.detach().cpu().tolist()):
        length = int(mask[index].sum())
        maximum = min(int(config.get("feature_time_mask_max_frames", 8)),
                      int(length * float(config.get("feature_time_mask_fraction", .05))))
        if maximum < 1:
            continue
        generator = torch.Generator(device=features.device)
        generator.manual_seed((int(config.get("seed", 42)) + identity + int(step) * 1000003) % ((1 << 63) - 1))
        if float(torch.rand((), device=features.device, generator=generator)) >= probability:
            continue
        for _ in range(int(config.get("feature_time_mask_count", 2))):
            width = int(torch.randint(1, maximum + 1, (), device=features.device, generator=generator))
            start = int(torch.randint(0, length - width + 1, (), device=features.device, generator=generator))
            output[index, start:start + width] = 0
    return output

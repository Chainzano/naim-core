"""Shared development scoring and deterministic training-only feature masking."""
import hashlib
import math


def validate_options(config):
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

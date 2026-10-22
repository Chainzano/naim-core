"""Bounded Flashlight CTC decoding and immutable decoder configuration."""
import json
from pathlib import Path


def beam_path(logits, bias, config):
    import numpy as np
    import torch
    if not len(logits):
        return torch.empty(0, dtype=torch.long)
    from flashlight.lib.text.decoder import CriterionType, LexiconFreeDecoder, LexiconFreeDecoderOptions, ZeroLM
    width = int(config.get("ctc_beam_size", 16))
    token_limit = min(int(config.get("ctc_beam_tokens", 32)), logits.shape[-1] - 1)
    # Keep per-frame top tokens on CUDA. Transfer a compact union, rather than
    # all 458k word scores for every frame, to the standard CPU decoder.
    values, indices = logits[:, 1:].topk(token_limit, dim=-1)
    indices = indices + 1
    vocabulary, inverse = torch.unique(indices, sorted=True, return_inverse=True)
    emissions = torch.full((len(logits), len(vocabulary) + 1), -float("inf"), device=logits.device)
    emissions[:, 0] = logits[:, 0].float() + bias
    emissions.scatter_(1, inverse.reshape(indices.shape) + 1, values.float())
    scores = np.ascontiguousarray(emissions.cpu().numpy(), dtype=np.float32)
    options = LexiconFreeDecoderOptions(width, token_limit + 1, float(config.get("ctc_beam_threshold", 20)),
                                       0, 0, True, CriterionType.CTC)
    decoder = LexiconFreeDecoder(options, ZeroLM(), -1, 0, [])
    results = decoder.decode(scores.ctypes.data, scores.shape[0], scores.shape[1])
    if not results:
        raise ValueError("bounded CTC decoder returned no hypothesis")
    mapping = [0, *vocabulary.cpu().tolist()]
    # Flashlight can pad the returned path with -1 outside the decoded frames.
    return torch.tensor([mapping[index] for index in results[0].tokens if index >= 0], dtype=torch.long)


def main():
    from artifact_transfer import verify
    from executor_sdk import artifact, request, result
    from progress import atomic_json
    from speech_checkpoint import copy_model_files
    from speech_diagnostics import validate_options
    from model_provenance import save_model_origin
    from executors.framework_support import FrameworkProgress
    value = request()
    source = value["inputs"]["model"]
    verify(source)
    target = Path(value["output_root"]) / "asr"
    copy_model_files(Path(source["path"]), target, FrameworkProgress(value))
    config = json.loads((target / "asr-config.json").read_text())
    config.update(value["parameters"])
    validate_options(config)
    atomic_json(target / "asr-config.json", config)
    save_model_origin(value, target, "stt", "gemma-audio-reader-v1")
    result({"model": artifact("model", target, format="gemma-audio-reader-v1", family="stt",
                              complete=True, profile_only=source.get("profile_only", False), requires_calibration=False)})


if __name__ == "__main__":
    main()

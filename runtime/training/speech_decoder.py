"""Bounded Flashlight CTC decoding and immutable decoder configuration."""
import heapq
import json
import math
from pathlib import Path
import shutil


def search_enabled(config, language):
    language = str(language or "auto").strip().lower().replace("_", "-").split("-")[0]
    return config.get("ctc_search", "greedy") == "flashlight" and (
        not config.get("ctc_lm_path") or language == config["ctc_lm_language"])


def probe_options(parameters):
    """Keep diagnostic search bounded without changing the saved decoder."""
    from speech_diagnostics import validate_options
    defaults = {"n_best": 8, "ctc_beam_size": 8, "ctc_beam_tokens": 32, "ctc_beam_threshold": 20}
    if not isinstance(parameters, dict) or set(parameters) - set(defaults):
        raise ValueError("decoder inspection has unknown search settings")
    options = {**defaults, **parameters}
    validate_options(options)
    count = options["n_best"]
    if isinstance(count, bool) or not isinstance(count, int) or not 1 <= count <= min(32, options["ctc_beam_size"]):
        raise ValueError("alternative count must be between one and the beam width, at most 32")
    return options


def combine_paths(previous, current, count):
    """Prune scored chunk combinations; retain blanks for CTC boundaries."""
    return heapq.nlargest(count, ({"tokens": left["tokens"] + right["tokens"],
                                   "score": left["score"] + right["score"]}
                                  for left in previous for right in current), key=lambda row: row["score"])


def beam_hypotheses(logits, bias, config, vocabulary=None, language_model=None, *, count=1):
    import numpy as np
    import torch
    width = int(config.get("ctc_beam_size", 16))
    if isinstance(count, bool) or not isinstance(count, int) or not 1 <= count <= min(128, width):
        raise ValueError("requested hypotheses must fit the bounded beam")
    if not len(logits):
        return [{"tokens": [], "score": 0.0}]
    from flashlight.lib.text.decoder import CriterionType, LexiconFreeDecoder, LexiconFreeDecoderOptions, ZeroLM
    token_limit = min(int(config.get("ctc_beam_tokens", 32)), logits.shape[-1] - 1)
    # Keep per-frame top tokens on CUDA. Transfer a compact union, rather than
    # all 458k word scores for every frame, to the standard CPU decoder.
    values, indices = logits[:, 1:].topk(token_limit, dim=-1)
    indices = indices + 1
    tokens, inverse = torch.unique(indices, sorted=True, return_inverse=True)
    emissions = torch.full((len(logits), len(tokens) + 1), -float("inf"), device=logits.device)
    emissions[:, 0] = logits[:, 0].float() + bias
    emissions.scatter_(1, inverse.reshape(indices.shape) + 1, values.float())
    scores = np.ascontiguousarray(emissions.cpu().numpy(), dtype=np.float32)
    compact_tokens = tokens.cpu().tolist()
    lm, weight = ZeroLM(), 0
    if config.get("ctc_lm_path"):
        if vocabulary is None or vocabulary.decoder != "word_embeddings" or language_model is None:
            raise ValueError("language model decoding requires a checked word dictionary and language model")
        from speech_language_model import flashlight_model
        if logits.shape[-1] != vocabulary.size:
            raise ValueError("language model dictionary differs from acoustic logits")
        words = [None, *[vocabulary.words[index - 1] for index in compact_tokens]]
        lm = flashlight_model(language_model, words)
        # Native KenLM returns log10 scores; configured weights use natural logs.
        weight = float(config["ctc_lm_weight"]) * math.log(10)
    options = LexiconFreeDecoderOptions(width, token_limit + 1, float(config.get("ctc_beam_threshold", 20)),
                                       weight, 0, True, CriterionType.CTC)
    decoder = LexiconFreeDecoder(options, lm, -1, 0, [])
    results = decoder.decode(scores.ctypes.data, scores.shape[0], scores.shape[1])
    if not results:
        raise ValueError("bounded CTC decoder returned no hypothesis")
    mapping = [0, *compact_tokens]
    # Flashlight can pad the returned path with -1 outside the decoded frames.
    selected = [{"tokens": [mapping[index] for index in item.tokens if index >= 0],
                 "score": float(item.score)} for item in results[:count]]
    if any(not math.isfinite(item["score"]) for item in selected):
        raise ValueError("bounded CTC decoder returned a nonfinite score")
    return selected


def beam_path(logits, bias, config, vocabulary=None, language_model=None):
    """Select the first path for standard transcription."""
    import torch
    return torch.tensor(beam_hypotheses(logits, bias, config, vocabulary, language_model)[0]["tokens"], dtype=torch.long)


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
    for key in ["ctc_lm_path", "ctc_lm_sha256", "ctc_lm_language"]:
        config.pop(key, None)
    if "language_model" in value["inputs"]:
        from artifact_transfer import safe_relative
        from executors.framework_support import checked_input
        from speech_language_model import FORMAT
        from executor_sdk import checksum
        if config.get("ctc_search") != "flashlight" or config.get("ctc_lm_weight", 0) <= 0:
            raise ValueError("language model decoding requires Flashlight and a positive weight")
        source = checked_input(value, "language_model")
        root = Path(source["path"])
        metadata = json.loads((root / "language-model.json").read_text())
        if metadata.get("format") != FORMAT or metadata.get("model_file") != "model.binary":
            raise ValueError("connect a checked binary word language model")
        model_file = safe_relative(metadata["model_file"])
        if metadata["vocabulary_sha256"] != checksum(target / "words.json"):
            raise ValueError("language model was built for a different reader dictionary")
        if metadata["model_sha256"] != checksum(root / model_file):
            raise ValueError("language model weights differ from their manifest")
        destination = target / "language_model"
        if destination.exists():
            shutil.rmtree(destination)
        shutil.copytree(root, destination, dirs_exist_ok=True)
        config.update(ctc_lm_path="language_model/" + model_file.as_posix(), ctc_lm_sha256=metadata["model_sha256"],
                      ctc_lm_language=metadata["language"])
    elif config.get("ctc_lm_weight", 0):
        raise ValueError("connect a language model before selecting its weight")
    elif (target / "language_model").exists():
        shutil.rmtree(target / "language_model")
    validate_options(config)
    atomic_json(target / "asr-config.json", config)
    save_model_origin(value, target, "stt", "gemma-audio-reader-v1")
    result({"model": artifact("model", target, format="gemma-audio-reader-v1", family="stt",
                              complete=True, profile_only=source.get("profile_only", False), requires_calibration=False)})


if __name__ == "__main__":
    main()

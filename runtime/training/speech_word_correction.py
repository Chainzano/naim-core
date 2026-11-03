"""Optional low-rank learned word scores; the initial correction is exactly zero."""
import math

import torch
from torch import nn


def rank(config, decoder=None):
    value = config.get("word_correction_rank", 0)
    if isinstance(value, bool) or not isinstance(value, int) or not 0 <= value <= 64:
        raise ValueError("word correction rank must be an integer from zero to 64")
    if value and (decoder or config.get("decoder")) != "word_embeddings":
        raise ValueError("word score correction requires the saved word dictionary")
    return value


def build(width, words, count, seed):
    if not count:
        return None
    # Linear constructors use the CPU default generator. Restore it so adding
    # this branch cannot move the Training sampler or dropout random stream.
    with torch.random.fork_rng(devices=[]):
        result = nn.Sequential(nn.Linear(width, count, bias=False), nn.Linear(count, words, bias=False))
    generator = torch.Generator(device="cpu").manual_seed(int(seed))
    nn.init.kaiming_uniform_(result[0].weight, a=math.sqrt(5), generator=generator)
    nn.init.zeros_(result[1].weight)
    return result


def continue_rank(config, saved):
    """Zero keeps a saved correction; changing its shape needs a new model."""
    requested = config.get("word_correction_rank", 0)
    previous = saved.get("word_correction_rank", 0)
    rank(config)
    rank(saved)
    if config.get("reader_initialization", "full") == "body":
        rank(config)
        return
    if previous:
        if requested not in {0, previous}:
            raise ValueError("keep the saved word correction rank or select a base reader")
        config["word_correction_rank"] = previous
    config["initial_word_correction_rank"] = previous


def initialize_state(model, state, config):
    """Keep trained corrections strict; only a declared base reader can add one."""
    names = {"word_correction.0.weight", "word_correction.1.weight"}
    present = names & state.keys()
    correction = getattr(model, "word_correction", None)
    if present and present != names:
        raise ValueError("saved word correction tensors are incomplete")
    if correction is None:
        return set()
    if not present:
        if config.get("initial_word_correction_rank", config.get("word_correction_rank", 0)):
            raise ValueError("the saved reader is missing its trained word correction")
        if torch.count_nonzero(correction[1].weight):
            raise ValueError("new word correction must start with zero output")
        return names
    if config.get("vocabulary_policy", "preserve") == "extend":
        old = state["word_correction.1.weight"]
        target = correction[1].weight.detach().cpu().clone()
        if old.ndim != 2 or old.shape[1] != target.shape[1] or len(old) > len(target):
            raise ValueError("saved word correction differs from the extended dictionary")
        target[:len(old)] = old
        state["word_correction.1.weight"] = target
    return set()

"""Standard weighted sampling with an epoch seed for distributed resume."""
from collections import Counter, defaultdict
import math
import re

import torch
from torch.utils.data import WeightedRandomSampler


class EpochWeightedSampler(WeightedRandomSampler):
    # Accelerate shards the shared global batch stream and calls set_epoch.
    def __init__(self, weights, seed):
        self.seed = int(seed)
        super().__init__(weights, len(weights), replacement=True, generator=torch.Generator())
        self.set_epoch(0)

    def set_epoch(self, epoch):
        self.epoch = int(epoch)

    def __iter__(self):
        self.generator.manual_seed(self.seed + self.epoch)
        return super().__iter__()


def mixture_weights(rows, sources, overrides=None):
    counts = {}
    for row in rows:
        name = row["dataset_source_name"]
        counts[name] = counts.get(name, 0) + 1
    probabilities = {source["name"]: source["sampling_weight"] for source in sources}
    if overrides:
        if set(overrides) != set(probabilities):
            raise ValueError("sampling overrides must name every source exactly once")
        probabilities = dict(overrides)
    if (set(counts) != set(probabilities) or any(isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or value < 0 for value in probabilities.values())
            or not any(value > 0 for value in probabilities.values())):
        raise ValueError("every mixture source needs rows and finite nonnegative weights with a positive total")
    return [probabilities[row["dataset_source_name"]] / counts[row["dataset_source_name"]] for row in rows]


def word_sampling_options(config):
    exponent = config.get("word_sampling_exponent", 0)
    boost = config.get("word_sampling_max_boost", 4)
    for name, value, low, high in [("word sampling exponent", exponent, 0, 1),
                                    ("word sampling boost", boost, 1, 10)]:
        if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value) or not low <= value <= high:
            raise ValueError(name + " is outside its finite allowed range")
    languages = config.get("word_sampling_languages", [])
    if (not isinstance(languages, list) or any(not isinstance(language, str) or not re.fullmatch(r"[a-z]{2,3}", language)
                                              for language in languages) or len(set(languages)) != len(languages)):
        raise ValueError("word sampling languages must contain distinct language codes")
    return {"exponent": exponent, "max_boost": boost, "languages": sorted(languages)}


def sampling_weights(rows, sources, config):
    """Adjust training rarity inside each source/language probability group."""
    if not rows:
        raise ValueError("training sampling requires nonempty records")
    policy = word_sampling_options(config)
    weights = mixture_weights(rows, sources, config.get("source_sampling_weights")) if sources else None
    if not policy["exponent"] or policy["max_boost"] == 1:
        return weights
    from speech_text import normalize
    weights = list(weights) if weights is not None else [1 / len(rows)] * len(rows)
    languages = set(policy["languages"])
    if languages - {row["language"] for row, weight in zip(rows, weights) if weight > 0}:
        raise ValueError("a word sampling language has no positive-probability training rows")
    groups, frequency = defaultdict(list), Counter()
    for index, row in enumerate(rows):
        if weights[index] > 0 and (not languages or row["language"] in languages):
            words = normalize(row["text"]).split()
            if not words:
                raise ValueError("word sampling requires nonempty training transcripts")
            frequency.update((row["language"], word) for word in words)
            groups[(row.get("dataset_source_name", ""), row["language"])].append(index)
    for indices in groups.values():
        scores = []
        for index in indices:
            row = rows[index]
            words = normalize(row["text"]).split()
            scores.append(sum(frequency[(row["language"], word)] ** -policy["exponent"] for word in words) / len(words))
        maximum = max(scores)
        proposals = [weights[index] * (1 + (policy["max_boost"] - 1) * score / maximum)
                     for index, score in zip(indices, scores)]
        mass, proposed_mass = sum(weights[index] for index in indices), sum(proposals)
        if proposed_mass:
            for index, proposed in zip(indices, proposals):
                weights[index] = proposed * mass / proposed_mass
    return weights


def sampling_summary(rows, weights, config):
    policy = word_sampling_options(config)
    groups = defaultdict(float)
    total = sum(weights) if weights is not None else len(rows)
    for index, row in enumerate(rows):
        groups[(row.get("dataset_source_name", ""), row["language"])] += weights[index] if weights is not None else 1
    return {**policy, "probabilities": [{"source": source, "language": language, "probability": mass / total}
                                      for (source, language), mass in sorted(groups.items())],
            "scope": "Expected source and language probabilities from training text. These are not observed sample counts."}


def eligible(metrics, constraints):
    for name, maximum in constraints.items():
        value = metrics.get(name)
        if value is None or not math.isfinite(value) or value > maximum:
            return False
    return True

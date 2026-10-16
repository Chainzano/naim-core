"""Standard weighted sampling with an epoch seed for distributed resume."""
import math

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


def eligible(metrics, constraints):
    for name, maximum in constraints.items():
        value = metrics.get(name)
        if value is None or not math.isfinite(value) or value > maximum:
            return False
    return True

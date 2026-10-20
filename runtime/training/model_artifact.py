"""Describe saved packages from measured files and loaded model metadata."""
from pathlib import Path


def package_size(path):
    return sum(file.stat().st_size for file in Path(path).rglob('*') if file.is_file())


def model_quantization(model):
    if getattr(model, 'is_loaded_in_4bit', False): return '4-bit'
    if getattr(model, 'is_loaded_in_8bit', False): return '8-bit'
    quantizer = getattr(model, 'hf_quantizer', None)
    if quantizer is None: return 'none'
    return str(getattr(getattr(quantizer, 'quantization_config', None), 'quant_method', 'unknown'))


def model_precision(model):
    """Count loaded parameter elements by dtype, without running the model."""
    from collections import Counter
    counts = Counter()
    for parameter in model.parameters():
        counts[str(parameter.dtype).removeprefix('torch.')] += parameter.numel()
    return dict(counts)

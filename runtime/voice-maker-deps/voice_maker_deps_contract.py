"""Validate the Voice Maker dependency image before the server layer builds.

The image carries PyTorch for the selected backend, vLLM and vLLM-Omni for
Qwen3-TTS, and the audio packages that the server uses.
Run as: python3 /runtime/voice-maker-deps/voice_maker_deps_contract.py
"""
import importlib.metadata
import importlib.util

import torch
import vllm

for module in ("numpy", "soundfile", "torchaudio", "vllm_omni"):
    assert importlib.util.find_spec(module) is not None, module + " is missing"
importlib.metadata.version("pyyaml")
assert vllm.__version__ == "0.26.0", f"unexpected vLLM version {vllm.__version__}"
assert importlib.metadata.version("vllm-omni").split("+", 1)[0] == "0.26.0", (
    "unexpected vLLM-Omni version " + importlib.metadata.version("vllm-omni")
)
print("Voice Maker runtime dependencies are ready:",
      torch.__version__, vllm.__version__, importlib.metadata.version("vllm-omni"))

"""Validate the Voice Maker dependency image before the server layer builds.

The image always carries PyTorch (for the selected backend) and OmniVoice.
vLLM and vLLM-Omni are bundled only when the backend provides them (CUDA from
the pip index, other backends from a local wheel); the Dockerfile records the
outcome in NAIM_VOICE_MAKER_VLLM_BUNDLED and this contract checks that it
matches reality.
Run as: python3 /runtime/voice-maker-deps/voice_maker_deps_contract.py
"""
import importlib.metadata
import importlib.util
import os

import numpy  # noqa: F401
import omnivoice  # noqa: F401
import soundfile  # noqa: F401
import torch
import torchaudio  # noqa: F401

importlib.metadata.version("pyyaml")

bundled = os.environ.get("NAIM_VOICE_MAKER_VLLM_BUNDLED", "0") == "1"
if bundled:
    import vllm
    import vllm_omni  # noqa: F401

    assert vllm.__version__ == "0.26.0", f"unexpected vLLM version {vllm.__version__}"
    assert importlib.metadata.version("vllm-omni").split("+", 1)[0] == "0.26.0", (
        "unexpected vLLM-Omni version " + importlib.metadata.version("vllm-omni")
    )
    print("Voice Maker runtime dependencies are ready (vLLM bundled):",
          torch.__version__, vllm.__version__,
          importlib.metadata.version("vllm-omni"))
else:
    assert importlib.util.find_spec("vllm") is None, (
        "vLLM is importable but the image was built without bundling it"
    )
    assert importlib.util.find_spec("vllm_omni") is None, (
        "vLLM-Omni is importable but the image was built without bundling it"
    )
    print("Voice Maker runtime dependencies are ready (omnivoice engine only):",
          torch.__version__)
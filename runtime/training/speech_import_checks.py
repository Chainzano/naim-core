"""Check speech library imports without loading a model or exposing a GPU."""
import argparse
import importlib.metadata
import json
from pathlib import Path
import shutil


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-packages", type=Path, required=True)
    args = parser.parse_args()
    expected = json.loads(args.base_packages.read_text())
    if "torch" not in expected or set(expected) - {"torch", "torchaudio"}:
        raise ValueError("Record the CUDA base torch and any installed torchaudio version")
    for name, version in expected.items():
        if importlib.metadata.version(name) != version:
            raise ValueError("Speech dependencies changed the CUDA base package: " + name)
    import torch
    import torchaudio
    if importlib.metadata.version("torchaudio").split("+")[0] != importlib.metadata.version("torch").split("+")[0]:
        raise ValueError("Torchaudio must match the installed PyTorch release")
    if torch.version.cuda is None:
        raise ValueError("Use a CUDA-enabled PyTorch base")
    if torch.cuda.is_available():
        raise ValueError("Speech import checks must not expose CUDA devices")
    if not all(shutil.which(tool) for tool in ["lmplz", "build_binary"]):
        raise ValueError("Speech language-model tools are incomplete")
    import jiwer
    import jsonschema
    import scipy
    import soundfile
    import wordfreq
    from transformers import Gemma4AudioModel, Trainer, TrainingArguments
    from audio_ctc import load_encoder
    from executors.speech import native_job
    import speech_frontend
    import gigaam
    import kenlm
    print("Speech library imports passed; no model was loaded")


if __name__ == "__main__":
    main()

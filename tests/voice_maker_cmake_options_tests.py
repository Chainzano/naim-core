"""Check real CMake defaults and preservation of explicit runtime settings."""
from pathlib import Path
import subprocess
import tempfile


def main():
    options = Path(__file__).resolve().parents[1] / "cmake" / "voice-maker-options.cmake"
    configured = {
        "NAIM_VOICE_MAKER_CUDA_DEPS_BASE_IMAGE": "pytorch/pytorch:2.9.0-cuda12.8-cudnn9-runtime",
        "NAIM_VOICE_MAKER_CUDA_AMD64_DEPS_BASE_IMAGE": "example.invalid/pinned@sha256:" + "a" * 64,
        "NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES": "torch==2.10.0+cu128 torchaudio==2.10.0+cu128",
        "NAIM_VOICE_MAKER_CUDA_TORCH_INDEX_ARGS": "--index-url https://download.pytorch.org/whl/cu128",
        "NAIM_VOICE_MAKER_ROCM_TORCH_PACKAGES": "torch==2.10.0 torchaudio==2.10.0",
    }
    with tempfile.TemporaryDirectory() as temporary:
        script = Path(temporary) / "options.cmake"
        script.write_text(f'include("{options.as_posix()}")\n' + "\n".join(
            f'if(NOT "${{{key}}}" STREQUAL "{value}")\n  message(FATAL_ERROR "Explicit {key} was changed")\nendif()'
            for key, value in configured.items()))
        subprocess.run(["cmake", *(f"-D{key}={value}" for key, value in configured.items()), "-P", str(script)], check=True)
        script.write_text(f'include("{options.as_posix()}")\n'
                          'if(NOT NAIM_VOICE_MAKER_CUDA_TORCH_INDEX_ARGS STREQUAL "--index-url https://download.pytorch.org/whl/cu130")\n'
                          '  message(FATAL_ERROR "Default CUDA package index changed")\nendif()\n')
        subprocess.run(["cmake", "-P", str(script)], check=True)
    print("ok: Voice Maker defaults and explicit runtime options")


if __name__ == "__main__":
    main()

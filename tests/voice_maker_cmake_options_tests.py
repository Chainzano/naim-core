"""Check the Voice Maker backend/device mapping that remains in CMake.

After the refactor, CMake only keeps build-control data (backend detection,
base images, required device). All package lists live in the Dockerfile.in
templates and are covered by tests/docker_backend_packages_tests.py.
"""
from pathlib import Path
import re

REPO = Path(__file__).resolve().parents[1]


def section(cmake, start, end):
    match = re.search(start + r"(?P<section>.*)" + end, cmake, re.S)
    if not match:
        raise AssertionError(f"missing CMake section: {start}")
    return match.group("section")


def main():
    cmake = (REPO / "CMakeLists.txt").read_text(encoding="utf-8")

    # Package selection must not leak back into CMake.
    for removed in (
        "BACK_END_DEPENDS_LIST",
        "NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES",
        "NAIM_VOICE_MAKER_ROCM_TORCH_PACKAGES",
        "NAIM_VOICE_MAKER_VULKAN_TORCH_PACKAGES",
        "NAIM_VOICE_MAKER_SYSTEM_INSTALL_COMMAND",
        "NAIM_VOICE_MAKER_TORCH_INSTALL_COMMAND",
        "NAIM_VOICE_MAKER_RUNTIME_INSTALL_COMMAND",
        "NAIM_VOICE_MAKER_DEPS_BASE_IMAGE",
        "NAIM_VLLM_JIT_SYSTEM_PACKAGES",
        "voice-maker-options.cmake",
    ):
        assert removed not in cmake, f"stale package control variable {removed!r} in CMakeLists.txt"

    cuda = section(cmake, r"if\(NAIM_ENABLE_CUDA\)", r"elseif\(NAIM_ENABLE_VULKAN\)")
    assert 'set(NAIM_VOICE_MAKER_REQUIRED_DEVICE "cuda")' in cuda

    vulkan = section(cmake, r"elseif\(NAIM_ENABLE_VULKAN\)", r"elseif\(NAIM_ENABLE_ROCM\)")
    assert 'set(NAIM_VOICE_MAKER_REQUIRED_DEVICE "cpu")' in vulkan

    rocm = section(cmake, r"elseif\(NAIM_ENABLE_ROCM\)", r"else\(\)")
    assert 'set(NAIM_VOICE_MAKER_REQUIRED_DEVICE "rocm")' in rocm

    assert 'set(NAIM_VOICE_MAKER_REQUIRED_DEVICE "cpu")' in cmake

    # Every backend configures the full Voice Maker image set; no Vulkan gate.
    for dockerfile in ("voice-maker-deps/Dockerfile", "voice-maker/Dockerfile"):
        expected = (
            f'configure_file_in(${{PROJECT_NAME}} '
            f'"${{CMAKE_CURRENT_SOURCE_DIR}}/runtime/{dockerfile}")'
        )
        assert expected in cmake, f"missing configure_file_in for {dockerfile}"
    assert 'STREQUAL "vulkan"' not in cmake

    print("ok: Voice Maker backend/device CMake mapping")


if __name__ == "__main__":
    main()
# Explicit runtime options are kept as supplied by the operator.
set(NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES
    ""
    CACHE STRING "Optional PyTorch packages used by the CUDA Voice Maker image when not supplied by the base image")
set(NAIM_VOICE_MAKER_CUDA_TORCH_INDEX_ARGS
    "--index-url https://download.pytorch.org/whl/cu130"
    CACHE STRING "PyTorch package index arguments used by the CUDA Voice Maker image")
set(NAIM_VOICE_MAKER_CUDA_DEPS_BASE_IMAGE
    ""
    CACHE STRING "Optional override for the CUDA Voice Maker dependency base image")
set(NAIM_VOICE_MAKER_CUDA_AMD64_DEPS_BASE_IMAGE
    ""
    CACHE STRING "Optional prebuilt CUDA Voice Maker dependency base image used for x86_64 builds")
set(NAIM_VOICE_MAKER_ROCM_TORCH_PACKAGES
    "torch==2.10.0+rocm7.1 torchaudio==2.10.0+rocm7.1"
    CACHE STRING "PyTorch packages used by the ROCm Voice Maker image")
set(NAIM_VOICE_MAKER_ROCM_TORCH_INDEX_ARGS
    "--index-url https://download.pytorch.org/whl/rocm7.1"
    CACHE STRING "PyTorch package index arguments used by the ROCm Voice Maker image")
set(NAIM_VOICE_MAKER_VULKAN_TORCH_PACKAGES
    ""
    CACHE STRING "Explicit Vulkan-capable PyTorch or engine packages for Voice Maker")
set(NAIM_VOICE_MAKER_VULKAN_TORCH_INDEX_ARGS
    ""
    CACHE STRING "Package index arguments for the explicit Vulkan Voice Maker packages")

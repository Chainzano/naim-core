cmake_minimum_required(VERSION 3.22)

option(CCACHE_ENABLED "Enable ccache support to improve build speed" ON)

option(NAIM_SKIP_VCPKG_TOOLCHAIN "Skip automatic vcpkg toolchain detection" OFF)
set(NAIM_CUDA_NVCC_JOBS "1" CACHE STRING
    "Maximum number of concurrent nvcc compile jobs for ggml-cuda when using Ninja")
option(NAIM_CONTROLLER_BUILD_LLAMA_QUANTIZE
       "Build llama-quantize before naim-controller for local model conversion tooling"
       OFF)
option(NAIM_ENABLE_LLAMA_RUNTIME
       "Configure llama.cpp and inference runtime targets"
       ON)
option(NAIM_ENABLE_TESTS "Build tests" ON)
option(NAIM_FEATURE_DELEGATION
       "Enable authenticated task delegation between approved nodes"
       OFF)

option(NAIM_BACKEND_AUTO_DETECT
       "Auto-detect a GPU backend when no backend was explicitly selected"
       ON)
option(NAIM_ENABLE_CUDA "Build llama.cpp runtime with CUDA backend" OFF)
option(NAIM_ENABLE_VULKAN "Build llama.cpp runtime with Vulkan backend" OFF)
option(NAIM_ENABLE_ROCM "Build llama.cpp runtime with ROCm backend" OFF)

set(_naim_cef_default OFF)
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Linux")
  set(_naim_cef_default ON)
endif()
option(NAIM_ENABLE_CEF_BROWSING "Enable CEF-backed browsing runtime support" ${_naim_cef_default})
option(NAIM_ENABLE_VOICE_MODULE
       "Configure whisper.cpp-backed Voice Listener runtime target"
       ON)
set(NAIM_CEF_DOWNLOAD_SHA256 "" CACHE STRING "SHA256 of the pinned CEF archive")
set(NAIM_CEF_ROOT "" CACHE PATH "Path to an unpacked CEF binary distribution")
set(NAIM_CEF_DOWNLOAD_URL "" CACHE STRING "Optional URL to a CEF binary distribution archive")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/voice-maker-options.cmake")

function(naim_is_amd64 output_var)
  string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _naim_system_processor)
  if(_naim_system_processor MATCHES "^(x86_64|amd64)$")
    set("${output_var}" TRUE PARENT_SCOPE)
  else()
    set("${output_var}" FALSE PARENT_SCOPE)
  endif()
endfunction()


if (CCACHE_ENABLED)
    include(cmake/ccache.cmake)
endif()

include(cmake/GIT.cmake)
updateGitVars()
cleanConfiguredFiles()

if(DEFINED VCPKG_INSTALLED_DIR AND DEFINED VCPKG_TARGET_TRIPLET)
  list(PREPEND CMAKE_PREFIX_PATH "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
  if(NOT DEFINED _VCPKG_INSTALLED_DIR)
    set(_VCPKG_INSTALLED_DIR "${VCPKG_INSTALLED_DIR}")
  endif()
endif()

if(NOT DEFINED CMAKE_DISABLE_FIND_PACKAGE_ICU)
  set(CMAKE_DISABLE_FIND_PACKAGE_ICU TRUE)
endif()

if(NOT NAIM_SKIP_VCPKG_TOOLCHAIN AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  set(_naim_vcpkg_candidates
      "$ENV{VCPKG_ROOT}"
      "${CMAKE_CURRENT_SOURCE_DIR}/.tools/vcpkg"
      "/mnt/d/example/tools/vcpkg"
      "$ENV{HOME}/vcpkg")

  find_program(_naim_vcpkg_executable NAMES vcpkg)
  if(_naim_vcpkg_executable)
    get_filename_component(_naim_vcpkg_bin_dir "${_naim_vcpkg_executable}" DIRECTORY)
    get_filename_component(_naim_vcpkg_root_from_path "${_naim_vcpkg_bin_dir}" DIRECTORY)
    list(APPEND _naim_vcpkg_candidates "${_naim_vcpkg_root_from_path}")
  endif()

  foreach(_naim_vcpkg_root IN LISTS _naim_vcpkg_candidates)
    if(_naim_vcpkg_root AND EXISTS "${_naim_vcpkg_root}/scripts/buildsystems/vcpkg.cmake")
      set(
        CMAKE_TOOLCHAIN_FILE
        "${_naim_vcpkg_root}/scripts/buildsystems/vcpkg.cmake"
        CACHE STRING "Vcpkg toolchain file"
      )
      message(STATUS "Using vcpkg toolchain: ${CMAKE_TOOLCHAIN_FILE}")
      break()
    endif()
  endforeach()

  unset(_naim_vcpkg_candidates)
  unset(_naim_vcpkg_executable CACHE)
  unset(_naim_vcpkg_bin_dir)
  unset(_naim_vcpkg_root)
  unset(_naim_vcpkg_root_from_path)
endif()

project(
  naim-node
  VERSION 0.1.${GIT_COMMIT_COUNT}
  LANGUAGES CXX
)
include(cmake/runtime-library-paths.cmake)

find_package(Threads REQUIRED)

function(naim_enable_strict_warnings target_name)
  if(MSVC)
    target_compile_options(${target_name} PRIVATE /W4)
  else()
    target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

include(cmake/NaimCEF.cmake)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}")


set(DOCKER_BASE_IMAGE "ubuntu:26.04" CACHE STRING "Base image matching the artifact build environment")
set(DOCKER_GPU_BASE_IMAGE "${DOCKER_BASE_IMAGE}")
set(BACK_END_DEPENDS_LIST "")
set(NAIM_EXTRA_DEPENDS_LIB "")
set(NAIM_RUNTIME_BACKEND "cpu")
set(NAIM_VOICE_MAKER_DEPS_BASE_IMAGE "${DOCKER_BASE_IMAGE}")
set(NAIM_VOICE_MAKER_REQUIRED_DEVICE "gpu")
set(NAIM_VOICE_MAKER_TORCH_INSTALL_COMMAND
    "python3 -c \"print('NAIM Voice Maker GPU dependencies are not installed for this backend; real synthesis requires CUDA or ROCm.')\"")
set(NAIM_VOICE_MAKER_SYSTEM_INSTALL_COMMAND "")
set(NAIM_VLLM_JIT_SYSTEM_PACKAGES
    "g++ gcc python3-dev"
    CACHE STRING
    "System packages needed by vLLM and runtime JIT compilation")
set(NAIM_VLLM_CUDA_JIT_SYSTEM_PACKAGES
    "cuda-nvcc-13-0 cuda-cudart-dev-13-0"
    CACHE STRING
    "Additional CUDA packages needed by FlashInfer runtime JIT compilation")
set(NAIM_VOICE_MAKER_VLLM_OMNI_REVISION "v0.26.0" CACHE STRING
    "Pinned vLLM-Omni revision used by the Qwen3-TTS Voice Maker runtime")
set(NAIM_VOICE_MAKER_VLLM_OMNI_VERSION "0.26.0" CACHE STRING
    "Expected vLLM-Omni package version used by the Qwen3-TTS Voice Maker runtime")
set(NAIM_VOICE_MAKER_VLLM_VERSION "0.26.0" CACHE STRING
    "Pinned vLLM version used by the Qwen3-TTS Voice Maker runtime")
if(NAIM_VOICE_MAKER_VLLM_OMNI_REVISION STREQUAL "v0.26.0rc1")
  set(NAIM_VOICE_MAKER_VLLM_OMNI_REVISION
      "v0.26.0"
      CACHE STRING "Pinned vLLM-Omni revision used by the Qwen3-TTS Voice Maker runtime" FORCE)
endif()
if(NAIM_VOICE_MAKER_VLLM_OMNI_VERSION STREQUAL "0.26.0rc1")
  set(NAIM_VOICE_MAKER_VLLM_OMNI_VERSION
      "0.26.0"
      CACHE STRING "Expected vLLM-Omni package version used by the Qwen3-TTS Voice Maker runtime" FORCE)
endif()
set(NAIM_VOICE_MAKER_RUNTIME_INSTALL_COMMAND
    "python3 -m pip install --break-system-packages --prefer-binary numpy soundfile pyyaml vllm==${NAIM_VOICE_MAKER_VLLM_VERSION} git+https://github.com/vllm-project/vllm-omni.git@${NAIM_VOICE_MAKER_VLLM_OMNI_REVISION} git+https://github.com/k2-fsa/OmniVoice.git")

# Select one implementation. Conflicting flags must not silently choose CUDA.
set(_naim_gpu_backends "")
foreach(_naim_flag NAIM_ENABLE_CUDA NAIM_ENABLE_ROCM NAIM_ENABLE_VULKAN)
  if(${_naim_flag})
    list(APPEND _naim_gpu_backends "${_naim_flag}")
  endif()
endforeach()
list(LENGTH _naim_gpu_backends _naim_gpu_backend_count)
if(_naim_gpu_backend_count GREATER 1)
  message(FATAL_ERROR "Select only one NAIM GPU backend: CUDA, ROCm or Vulkan.")
endif()

if(NAIM_ENABLE_LLAMA_RUNTIME)
  include(FetchContent)

  set(NAIM_LLAMA_CPP_GIT_TAG "57ebaf4edd99ea675f256ae2286cd99206dbfcd1" CACHE STRING
      "Pinned ggml-org/llama.cpp revision used for naim runtime binaries")
  set(NAIM_LLAMA_CPP_SOURCE_DIR "" CACHE PATH
      "Optional local llama.cpp source directory override for naim runtime binaries")

  if(DEFINED BUILD_SHARED_LIBS)
    set(_naim_saved_build_shared_libs "${BUILD_SHARED_LIBS}")
    set(_naim_restore_build_shared_libs ON)
  else()
    set(_naim_restore_build_shared_libs OFF)
  endif()

  set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static llama.cpp for naim runtime binaries" FORCE)
  set(LLAMA_BUILD_COMMON ON CACHE BOOL "" FORCE)
  set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
  set(LLAMA_BUILD_TOOLS ON CACHE BOOL "" FORCE)
  set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
  set(LLAMA_BUILD_SERVER ON CACHE BOOL "" FORCE)
  set(LLAMA_BUILD_UI OFF CACHE BOOL "" FORCE)
  set(LLAMA_OPENSSL OFF CACHE BOOL "" FORCE)
  set(LLAMA_USE_SYSTEM_GGML OFF CACHE BOOL "" FORCE)
  set(GGML_RPC ON CACHE BOOL "" FORCE)
  set(GGML_CUDA OFF CACHE BOOL "" FORCE)
  set(GGML_HIP OFF CACHE BOOL "" FORCE)
  set(GGML_NATIVE OFF CACHE BOOL "" FORCE)
  set(GGML_VULKAN OFF CACHE BOOL "" FORCE)

  if(NAIM_BACKEND_AUTO_DETECT AND NOT NAIM_ENABLE_CUDA AND NOT NAIM_ENABLE_VULKAN AND NOT NAIM_ENABLE_ROCM)
    # --- Auto-detection logic ---
    message(STATUS "Detecting available GPU hardware...")

    # 1. Check for CUDA (NVIDIA)
    find_package(CUDAToolkit QUIET)
    if(CUDAToolkit_FOUND)
        set(NAIM_ENABLE_CUDA ON)
        message(STATUS "Result: NVIDIA CUDA detected and enabled.")

    # 2. Check for ROCm / HIP (AMD)
    else()
      # Looking for rocminfo to test installed rocm libraryes
      find_program(ROCMINFO_EXECUTABLE NAMES rocminfo)
      if(ROCMINFO_EXECUTABLE)
        # run info procees to get info about available devices (use rocm only if GPU is exists)
        execute_process(
          COMMAND ${ROCMINFO_EXECUTABLE}
          RESULT_VARIABLE ROCMINFO_RESULT
          OUTPUT_VARIABLE ROCMINFO_OUTPUT
          ERROR_VARIABLE ROCMINFO_ERROR
          OUTPUT_STRIP_TRAILING_WHITESPACE
        )

        if(ROCMINFO_RESULT EQUAL 0 AND ROCMINFO_OUTPUT MATCHES "Marketing Name:.*AMD")
          set(NAIM_ENABLE_ROCM ON)
          message(STATUS "Result: ROCm environment and AMD GPU successfully verified via rocminfo.")
        else()
          message(STATUS "rocminfo found, but no active AMD GPU detected or driver issue present.")
        endif()
      endif()

    # 3. Check for Vulkan (Universal fallback for Intel/AMD/NVIDIA)
      if(NOT NAIM_ENABLE_ROCM)
          find_package(Vulkan QUIET COMPONENTS glslc)
          if(Vulkan_FOUND)
              set(NAIM_ENABLE_VULKAN ON)
              message(STATUS "Result: Vulkan detected and enabled.")
          else()
              message(WARNING "Result: No supported GPU backend detected. Falling back to CPU.")
          endif()
      endif()
    endif()

  endif()

  if(NAIM_ENABLE_CUDA)
    # llama.cpp needs Blackwell FP4/MXFP4 kernels to be compiled for the
    # architecture-specific 12Xa targets. CMake's native CUDA detection reports
    # RTX PRO 6000 Blackwell as plain sm_120, which makes ptxas reject those
    # kernels. Keep native detection opt-in and let llama.cpp choose its supported
    # explicit CUDA architecture list by default. For host-specific images, set
    # NAIM_CUDA_ARCHITECTURES explicitly, for example 120a-real on buildhost.
    set(NAIM_CUDA_ARCHITECTURES "" CACHE STRING
        "Explicit CUDA architectures for ggml-cuda builds; empty lets llama.cpp choose defaults")
    option(NAIM_CUDA_NATIVE "Prefer native CUDA architectures for ggml-cuda builds" OFF)
    if(NAIM_CUDA_ARCHITECTURES)
      set(NAIM_CUDA_NATIVE OFF CACHE BOOL "" FORCE)
      set(CMAKE_CUDA_ARCHITECTURES
          "${NAIM_CUDA_ARCHITECTURES}"
          CACHE STRING "Explicit CUDA architectures for naim ggml-cuda builds" FORCE)
    endif()
    set(GGML_NATIVE ${NAIM_CUDA_NATIVE} CACHE BOOL "" FORCE)

    if(NOT DEFINED CUDAToolkit_ROOT OR "${CUDAToolkit_ROOT}" STREQUAL "")
      set(_naim_cuda_root_candidates
          "$ENV{CUDA_TOOLKIT_ROOT_DIR}"
          "$ENV{CUDA_HOME}"
          "$ENV{CUDA_PATH}"
          "/usr/local/cuda-13.1"
          "/usr/local/cuda"
          "/usr/local/cuda-13.2"
          "/usr/local/cuda-13.0"
          "/usr/local/cuda-12.9"
          "/usr/local/cuda-12.8"
          "/usr/local/cuda-12.7"
          "/usr/local/cuda-12.6"
          "/usr/local/cuda-12.5"
          "/usr/local/cuda-12.4"
          "/usr/local/cuda-12.3"
          "/usr/local/cuda-12.2"
          "/usr/local/cuda-12.1"
          "/usr/local/cuda-12.0"
          "/usr/lib/nvidia-cuda-toolkit")

      find_program(_naim_nvcc_executable NAMES nvcc)
      if(_naim_nvcc_executable)
        get_filename_component(_naim_nvcc_bin_dir "${_naim_nvcc_executable}" DIRECTORY)
        get_filename_component(_naim_nvcc_root_from_path "${_naim_nvcc_bin_dir}" DIRECTORY)
        list(PREPEND _naim_cuda_root_candidates "${_naim_nvcc_root_from_path}")
      endif()

      foreach(_naim_cuda_root IN LISTS _naim_cuda_root_candidates)
        if(_naim_cuda_root AND EXISTS "${_naim_cuda_root}/include/cuda_runtime.h")
          set(CUDAToolkit_ROOT "${_naim_cuda_root}" CACHE PATH "Detected CUDA toolkit root")
          if(NOT DEFINED CMAKE_CUDA_COMPILER AND EXISTS "${_naim_cuda_root}/bin/nvcc")
            set(CMAKE_CUDA_COMPILER
                "${_naim_cuda_root}/bin/nvcc"
                CACHE FILEPATH "Detected CUDA compiler")
          endif()
          message(STATUS "Using detected CUDA toolkit: ${CUDAToolkit_ROOT}")
          break()
        endif()
      endforeach()

      unset(_naim_cuda_root_candidates)
      unset(_naim_nvcc_executable CACHE)
      unset(_naim_nvcc_bin_dir)
      unset(_naim_nvcc_root_from_path)
      unset(_naim_cuda_root)
    endif()

    set(_naim_cuda_available OFF)
    if(DEFINED CUDAToolkit_ROOT AND EXISTS "${CUDAToolkit_ROOT}/include/cuda_runtime.h")
      set(_naim_cuda_available ON)
    elseif(DEFINED CMAKE_CUDA_COMPILER)
      get_filename_component(_naim_cuda_bin_dir "${CMAKE_CUDA_COMPILER}" DIRECTORY)
      get_filename_component(_naim_cuda_root_from_compiler "${_naim_cuda_bin_dir}" DIRECTORY)
      if(EXISTS "${_naim_cuda_root_from_compiler}/include/cuda_runtime.h")
        set(_naim_cuda_available ON)
      endif()
    endif()
    if(NOT _naim_cuda_available)
      message(FATAL_ERROR
        "CUDA toolkit is required for naim-node inference runtime builds. "
        "Provide CUDAToolkit_ROOT or CMAKE_CUDA_COMPILER so GGML_CUDA can be enabled, "
        "or configure with -DNAIM_ENABLE_CUDA=OFF.")
    endif()
    set(GGML_CUDA ON CACHE BOOL "" FORCE)

    message(STATUS "Naim runtime: CUDA")
    message(STATUS "Naim CUDA native architectures: ${NAIM_CUDA_NATIVE}")
    message(STATUS "Naim CUDA explicit architectures: ${NAIM_CUDA_ARCHITECTURES}")
    add_definitions(-DNAIM_RUNTIME_CUDA)
    set(DOCKER_GPU_BASE_IMAGE "nvidia/cuda:13.0.1-runtime-ubuntu24.04")
    string(APPEND NAIM_VLLM_JIT_SYSTEM_PACKAGES
           " ${NAIM_VLLM_CUDA_JIT_SYSTEM_PACKAGES} libcurand-dev-13-0")
    set(BACK_END_DEPENDS_LIST libibverbs1)
    set(NAIM_RUNTIME_BACKEND "cuda")
    naim_is_amd64(_naim_voice_maker_amd64)
    if(NAIM_VOICE_MAKER_CUDA_DEPS_BASE_IMAGE)
      set(NAIM_VOICE_MAKER_DEPS_BASE_IMAGE "${NAIM_VOICE_MAKER_CUDA_DEPS_BASE_IMAGE}")
    elseif(_naim_voice_maker_amd64 AND NAIM_VOICE_MAKER_CUDA_AMD64_DEPS_BASE_IMAGE)
      set(NAIM_VOICE_MAKER_DEPS_BASE_IMAGE "${NAIM_VOICE_MAKER_CUDA_AMD64_DEPS_BASE_IMAGE}")
    else()
      set(NAIM_VOICE_MAKER_DEPS_BASE_IMAGE "${DOCKER_GPU_BASE_IMAGE}")
    endif()
    set(NAIM_VOICE_MAKER_REQUIRED_DEVICE "cuda")
    set(_naim_voice_maker_cuda_deps_preloaded OFF)
    if(_naim_voice_maker_amd64 AND NOT NAIM_VOICE_MAKER_DEPS_BASE_IMAGE STREQUAL DOCKER_GPU_BASE_IMAGE)
      set(_naim_voice_maker_cuda_deps_preloaded ON)
    endif()
    if(NOT _naim_voice_maker_cuda_deps_preloaded AND NOT NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES)
      set(NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES
          "torch==2.11.0+cu130 torchaudio==2.11.0+cu130 torchvision==0.26.0+cu130")
      set(NAIM_VOICE_MAKER_CUDA_TORCH_INDEX_ARGS
          "--index-url https://download.pytorch.org/whl/cu130")
    endif()
    if(NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES)
      if(_naim_voice_maker_cuda_deps_preloaded)
        set(NAIM_VOICE_MAKER_TORCH_INSTALL_COMMAND
            "python3 -m pip install --break-system-packages --prefer-binary --no-deps ${NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES} ${NAIM_VOICE_MAKER_CUDA_TORCH_INDEX_ARGS}")
      else()
        set(NAIM_VOICE_MAKER_TORCH_INSTALL_COMMAND
            "python3 -m pip install --break-system-packages --prefer-binary ${NAIM_VOICE_MAKER_CUDA_TORCH_PACKAGES} ${NAIM_VOICE_MAKER_CUDA_TORCH_INDEX_ARGS}")
      endif()
    else()
      set(NAIM_VOICE_MAKER_TORCH_INSTALL_COMMAND
          "python3 -c \"import torch, torchaudio; print('Voice Maker torch', torch.__version__, 'torchaudio', torchaudio.__version__)\"")
    endif()
    if(_naim_voice_maker_cuda_deps_preloaded)
      set(NAIM_VOICE_MAKER_SYSTEM_INSTALL_COMMAND
          "command -v python3 && command -v git && python3 -c \"import ctypes.util; assert ctypes.util.find_library('sndfile'), 'libsndfile is required'\"")
      set(NAIM_VOICE_MAKER_RUNTIME_INSTALL_COMMAND
          "python3 -m pip install --break-system-packages --prefer-binary pyyaml vllm==${NAIM_VOICE_MAKER_VLLM_VERSION} git+https://github.com/vllm-project/vllm-omni.git@${NAIM_VOICE_MAKER_VLLM_OMNI_REVISION} && python3 -c \"import importlib.metadata, numpy, soundfile, omnivoice, torch, torchaudio, torchvision, vllm, vllm_omni; cuda=tuple(int(v) for v in torch.version.cuda.split('.')[:2]); omni=importlib.metadata.version('vllm-omni').split('+', 1)[0]; assert cuda >= (13, 0), 'SM 12.x Voice Maker requires PyTorch CUDA 13.0 or newer'; assert vllm.__version__ == '${NAIM_VOICE_MAKER_VLLM_VERSION}'; assert omni == '${NAIM_VOICE_MAKER_VLLM_OMNI_VERSION}'; print('Voice Maker runtime dependencies are ready:', torch.__version__, torch.version.cuda, vllm.__version__, omni)\"")
    else()
      set(NAIM_VOICE_MAKER_SYSTEM_INSTALL_COMMAND
          "apt-get update && apt-get install -y --no-install-recommends --no-install-suggests ca-certificates git libsndfile1 python3 python3-pip ${BACK_END_DEPENDS_LIST} && rm -rf /var/lib/apt/lists/*")
      set(NAIM_VOICE_MAKER_RUNTIME_INSTALL_COMMAND
          "python3 -m pip install --break-system-packages --prefer-binary numpy soundfile pyyaml vllm==${NAIM_VOICE_MAKER_VLLM_VERSION} git+https://github.com/vllm-project/vllm-omni.git@${NAIM_VOICE_MAKER_VLLM_OMNI_REVISION} git+https://github.com/k2-fsa/OmniVoice.git && python3 -c \"import importlib.metadata, torch, torchaudio, torchvision, vllm, vllm_omni; cuda=tuple(int(v) for v in torch.version.cuda.split('.')[:2]); omni=importlib.metadata.version('vllm-omni').split('+', 1)[0]; assert cuda >= (13, 0), 'SM 12.x Voice Maker requires PyTorch CUDA 13.0 or newer'; assert vllm.__version__ == '${NAIM_VOICE_MAKER_VLLM_VERSION}'; assert omni == '${NAIM_VOICE_MAKER_VLLM_OMNI_VERSION}'; print('Voice Maker CUDA dependencies are compatible:', torch.__version__, torch.version.cuda, vllm.__version__, omni)\"")
    endif()

  elseif(NAIM_ENABLE_VULKAN)
    find_package(Vulkan REQUIRED COMPONENTS glslc)
    find_package(SPIRV-Headers CONFIG REQUIRED)
    message(STATUS "Vulkan Found: ${Vulkan_FOUND}")
    message(STATUS "Vulkan Include: ${Vulkan_INCLUDE_DIRS}")
    message(STATUS "Vulkan Libraries: ${Vulkan_LIBRARIES}")

    set(GGML_VULKAN ON CACHE BOOL "" FORCE)
    message(STATUS "Naim runtime: VULKAN")
    add_definitions(-DNAIM_RUNTIME_VULKAN)

    # The NVIDIA Vulkan ICD links libXext even for headless compute.
    set(BACK_END_DEPENDS_LIST libvulkan1\ mesa-vulkan-drivers\ vulkan-tools\ libxext6)
    set(NAIM_EXTRA_DEPENDS_LIB Vulkan::Vulkan)
    set(NAIM_RUNTIME_BACKEND "vulkan")
    message(STATUS "Vulkan supports native inference; PyTorch training, vLLM and Voice Maker images are excluded.")

  elseif(NAIM_ENABLE_ROCM)

    find_package(rocm_smi REQUIRED)
    message(STATUS "Rocm Found: ${rocm_smi_FOUND}")
    message(STATUS "Rocm Include: ${rocm_smi_INCLUDE_DIRS}")
    message(STATUS "Rocm Libraries: ${rocm_smi_LIBRARIES}")

    set(GGML_HIP ON CACHE BOOL "" FORCE)
    set(AMDGPU_TARGETS "gfx1030;gfx1100;gfx1101;gfx1102;gfx1200;gfx1201"
        CACHE STRING "AMD GPU architectures for the HIP runtime")
    set(NAIM_ROCM_BASE_IMAGE "rocm/dev-ubuntu-24.04:7.1.1-complete"
        CACHE STRING "ROCm base matching the HIP artifact build environment")
    set(DOCKER_GPU_BASE_IMAGE "${NAIM_ROCM_BASE_IMAGE}")

    message(STATUS "Naim runtime: ROCm")
    add_definitions(-DNAIM_RUNTIME_ROCM)

    set(NAIM_EXTRA_DEPENDS_LIB amd_smi)
    set(NAIM_RUNTIME_BACKEND "rocm")
    set(NAIM_VOICE_MAKER_REQUIRED_DEVICE "rocm")
    set(NAIM_VOICE_MAKER_TORCH_INSTALL_COMMAND
        "python3 -m pip install --break-system-packages --prefer-binary ${NAIM_VOICE_MAKER_ROCM_TORCH_PACKAGES} ${NAIM_VOICE_MAKER_ROCM_TORCH_INDEX_ARGS}")

  else()
    # choose backed depends of the envirement

    message(STATUS "Naim runtime: NONE")
    add_definitions(-DNAIM_RUNTIME_NONE)
  endif()

  message(STATUS "Voice Maker runtime backend: ${NAIM_RUNTIME_BACKEND}")
  message(STATUS "Voice Maker required device: ${NAIM_VOICE_MAKER_REQUIRED_DEVICE}")
  message(STATUS "Voice Maker dependency base image: ${NAIM_VOICE_MAKER_DEPS_BASE_IMAGE}")
  if(NOT NAIM_VOICE_MAKER_SYSTEM_INSTALL_COMMAND)
    set(NAIM_VOICE_MAKER_SYSTEM_INSTALL_COMMAND
        "apt-get update && apt-get install -y --no-install-recommends --no-install-suggests ca-certificates git libsndfile1 python3 python3-pip ${BACK_END_DEPENDS_LIST} && rm -rf /var/lib/apt/lists/*")
  endif()

  configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/base/Dockerfile")
  configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/gpu-base/Dockerfile")
  configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/infer/Dockerfile")
  if(NOT NAIM_RUNTIME_BACKEND STREQUAL "vulkan")
    configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/vllm-deps/Dockerfile")
    configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/vllm/Dockerfile")
  endif()
  configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/worker/Dockerfile")
  if(NOT NAIM_RUNTIME_BACKEND STREQUAL "vulkan")
    configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/training-deps/Dockerfile")
  endif()
  configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/maglev-service/Dockerfile")
  if(NAIM_FEATURE_DELEGATION)
    configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/connector-server/Dockerfile")
  endif()

  if(NAIM_LLAMA_CPP_SOURCE_DIR AND EXISTS "${NAIM_LLAMA_CPP_SOURCE_DIR}/CMakeLists.txt")
    FetchContent_Declare(
      llama_cpp
      SOURCE_DIR "${NAIM_LLAMA_CPP_SOURCE_DIR}"
    )
  else()
    FetchContent_Declare(
      llama_cpp
      GIT_REPOSITORY https://github.com/ggml-org/llama.cpp.git
      GIT_TAG ${NAIM_LLAMA_CPP_GIT_TAG}
      GIT_SHALLOW TRUE
      GIT_PROGRESS TRUE
    )
  endif()
  FetchContent_MakeAvailable(llama_cpp)
  if(TARGET ggml-vulkan)
    # The pinned backend finds these headers but does not attach their include path.
    target_link_libraries(ggml-vulkan PRIVATE SPIRV-Headers::SPIRV-Headers)
  endif()

  #hip can be build only on release mode
  if (TARGET ggml-hip)
      target_compile_options(ggml-hip PRIVATE -O3 -g0)
  endif()

  # llama.cpp is an external dependency and should not inherit NAIM's C++23
  # requirement. Current pinned llama.cpp T5 graph specializations are accepted
  # by Apple clang under C++20 but rejected under C++23.
  foreach(_naim_llama_cpp_target
      llama
      llama-common
      llama-gguf
      llama-llava
      llama-minicpmv
      llama-server)
    if(TARGET ${_naim_llama_cpp_target})
      set_property(TARGET ${_naim_llama_cpp_target} PROPERTY CXX_STANDARD 20)
      set_property(TARGET ${_naim_llama_cpp_target} PROPERTY CXX_STANDARD_REQUIRED ON)
      set_property(TARGET ${_naim_llama_cpp_target} PROPERTY CXX_EXTENSIONS OFF)
    endif()
  endforeach()

  if(NAIM_ENABLE_CUDA AND TARGET ggml-cuda AND CMAKE_GENERATOR STREQUAL "Ninja")
    if(NAIM_CUDA_NVCC_JOBS MATCHES "^[1-9][0-9]*$")
      set_property(GLOBAL APPEND PROPERTY JOB_POOLS "naim_cuda_pool=${NAIM_CUDA_NVCC_JOBS}")
      set_property(TARGET ggml-cuda PROPERTY JOB_POOL_COMPILE naim_cuda_pool)
      message(STATUS "Using ggml-cuda compile pool size: ${NAIM_CUDA_NVCC_JOBS}")
    else()
      message(WARNING
        "NAIM_CUDA_NVCC_JOBS='${NAIM_CUDA_NVCC_JOBS}' is not a positive integer; "
        "ggml-cuda will use the default global compile pool")
    endif()
  endif()

  if(_naim_restore_build_shared_libs)
    set(BUILD_SHARED_LIBS "${_naim_saved_build_shared_libs}" CACHE BOOL "Build shared libs" FORCE)
  else()
    unset(BUILD_SHARED_LIBS CACHE)
  endif()
endif()

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/naim-runtime-backend.txt" "${NAIM_RUNTIME_BACKEND}\n")

find_package(Boost REQUIRED COMPONENTS json regex)
find_package(unofficial-sqlite3 CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)
set(NAIM_CPP_HTTPLIB_GIT_TAG "v0.26.0" CACHE STRING
    "Pinned cpp-httplib release used by NAIM HTTP transports and voice runtime")
set(NAIM_CPP_HTTPLIB_SOURCE_DIR "" CACHE PATH
    "Optional prepared cpp-httplib source directory for mirrored CI builds")
include(FetchContent)
if(NAIM_CPP_HTTPLIB_SOURCE_DIR)
  if(NOT EXISTS "${NAIM_CPP_HTTPLIB_SOURCE_DIR}/httplib.h")
    message(FATAL_ERROR "Prepared cpp-httplib source has no httplib.h")
  endif()
  FetchContent_Declare(naim_http_decoder SOURCE_DIR "${NAIM_CPP_HTTPLIB_SOURCE_DIR}"
    SOURCE_SUBDIR naim-header-only)
else()
  FetchContent_Declare(naim_http_decoder
    GIT_REPOSITORY https://github.com/yhirose/cpp-httplib.git
    GIT_TAG ${NAIM_CPP_HTTPLIB_GIT_TAG} GIT_SHALLOW TRUE
    SOURCE_SUBDIR naim-header-only)
endif()
FetchContent_MakeAvailable(naim_http_decoder)
add_library(naim-http-decoder-headers INTERFACE)
target_include_directories(naim-http-decoder-headers INTERFACE "${naim_http_decoder_SOURCE_DIR}")
find_package(nlohmann_json_schema_validator CONFIG REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(CURL REQUIRED)
set(_naim_disable_find_package_icu "${CMAKE_DISABLE_FIND_PACKAGE_ICU}")
set(CMAKE_DISABLE_FIND_PACKAGE_ICU FALSE)
find_package(ICU REQUIRED COMPONENTS uc)
set(CMAKE_DISABLE_FIND_PACKAGE_ICU "${_naim_disable_find_package_icu}")
if(NOT TARGET OpenSSL::Crypto AND OPENSSL_CRYPTO_LIBRARY)
  add_library(OpenSSL::Crypto UNKNOWN IMPORTED)
  set_target_properties(OpenSSL::Crypto PROPERTIES
    IMPORTED_LOCATION "${OPENSSL_CRYPTO_LIBRARY}"
  )
  if(OPENSSL_INCLUDE_DIR AND EXISTS "${OPENSSL_INCLUDE_DIR}")
    set_target_properties(OpenSSL::Crypto PROPERTIES
      INTERFACE_INCLUDE_DIRECTORIES "${OPENSSL_INCLUDE_DIR}"
    )
  endif()
endif()
find_package(RocksDB CONFIG REQUIRED)
find_package(unofficial-sodium CONFIG REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(LibArchive REQUIRED)
naim_configure_cef_support()

add_library(
  naim-common
  common/src/planning/compose_renderer.cpp
  common/src/platform/posix_file_descriptor.cpp
  common/src/security/crypto_utils.cpp
  common/src/security/operator_service_token_reader.cpp
  common/src/storage/file_batch.cpp
  common/src/runtime/hugging_face_auth.cpp
  common/src/state/demo_state.cpp
  common/src/planning/execution_plan.cpp
  common/src/importing/import_bundle.cpp
  common/src/knowledge/knowledge_interfaces.cpp
  common/src/knowledge/knowledge_types.cpp
  common/src/knowledge/client_sync_access_codec.cpp
  common/src/runtime/infer_runtime_config.cpp
  common/src/runtime/model_runtime_paths.cpp
  common/src/runtime/prompt_token_budget.cpp
  common/src/runtime/prompt_token_budget_error.cpp
  common/src/runtime/prompt_tokenizer.cpp
  common/src/runtime/model_adapter.cpp
  common/src/planning/planner.cpp
  common/src/planning/reconcile.cpp
  common/src/runtime/runtime_status.cpp
  common/src/state/auth_repository.cpp
  common/src/state/assignment_repository.cpp
  common/src/state/controller_settings_repository.cpp
  common/src/state/desired_state_repository.cpp
  common/src/state/desired_state_sqlite_codec.cpp
  common/src/state/desired_state_placement_resolver.cpp
  common/src/state/desired_state_v2_projector.cpp
  common/src/state/desired_state_v2_projector_support.cpp
  common/src/state/desired_state_v2_renderer.cpp
  common/src/state/desired_state_v2_validator.cpp
  common/src/state/disk_runtime_repository.cpp
  common/src/state/event_repository.cpp
  common/src/state/interaction_repository.cpp
  common/src/state/interaction_direct_proxy_secret.cpp
  common/src/state/model_library_repository.cpp
  common/src/state/model_training_repository.cpp
  common/src/state/node_availability_repository.cpp
  common/src/state/observation_repository.cpp
  common/src/state/plane_repository.cpp
  common/src/state/registered_host_repository.cpp
  common/src/state/scheduler_repository.cpp
  common/src/state/sqlite_statement.cpp
  common/src/state/sqlite_store_schema.cpp
  common/src/state/sqlite_store_status_codec.cpp
  common/src/state/sqlite_store_support.cpp
  common/src/state/skills_factory_repository.cpp
  common/src/planning/scheduling_policy.cpp
  common/src/state/state_json_runtime_codecs.cpp
  common/src/state/state_json_settings_codecs.cpp
  common/src/state/state_json.cpp
  common/src/state/sqlite_store.cpp
  common/src/runtime/command_line.cpp

)

target_include_directories(naim-common PUBLIC common/include)
target_link_libraries(
  naim-common
  PUBLIC
    naim-http-decoder-headers
    nlohmann_json::nlohmann_json
    OpenSSL::Crypto
    unofficial-sodium::sodium
    unofficial::sqlite3::sqlite3
    RocksDB::rocksdb
    Boost::headers
    ICU::uc
)
naim_enable_strict_warnings(naim-common)

add_library(
  naim-webgateway-runtime
  controller/src/http/controller_http_server_support.cpp
  controller/src/infra/controller_network_manager.cpp
  runtime/browsing/src/cef_browser_backend.cpp
  runtime/browsing/src/cef_support.cpp
  runtime/browsing/src/process_support.cpp
  runtime/browsing/src/browsing_server.cpp
)
target_include_directories(
  naim-webgateway-runtime PUBLIC common/include controller/include runtime/browsing/include)
target_link_libraries(
  naim-webgateway-runtime PRIVATE naim-common Threads::Threads Boost::regex)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-webgateway-runtime PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(naim-webgateway-runtime PRIVATE zstd::libzstd_static)
endif()
if(NAIM_WITH_CEF)
  target_link_libraries(naim-webgateway-runtime PRIVATE naim-cef naim-cef-wrapper)
  target_compile_definitions(
    naim-webgateway-runtime PRIVATE NAIM_WITH_CEF=1 USING_CEF_SHARED=1)
endif()
naim_enable_strict_warnings(naim-webgateway-runtime)

set(
  NAIM_CONTROLLER_TELEMETRY_SOURCES
  controller/src/telemetry/telemetry_alert_builder.cpp
  controller/src/telemetry/telemetry_clock.cpp
  controller/src/telemetry/telemetry_environment_reader.cpp
  controller/src/telemetry/telemetry_frame_health_policy.cpp
  controller/src/telemetry/telemetry_frame_json_builder.cpp
  controller/src/telemetry/telemetry_frame_matcher.cpp
  controller/src/telemetry/telemetry_frame_normalizer.cpp
  controller/src/telemetry/telemetry_frame_ring_buffer.cpp
  controller/src/telemetry/telemetry_frame_sequence_less.cpp
  controller/src/telemetry/telemetry_health_builder.cpp
  controller/src/telemetry/telemetry_history_downsampler.cpp
  controller/src/telemetry/telemetry_live_store.cpp
  controller/src/telemetry/telemetry_live_store_services.cpp
  controller/src/telemetry/telemetry_live_store_state.cpp
  controller/src/telemetry/telemetry_node_alert_builder.cpp
  controller/src/telemetry/telemetry_node_health_builder.cpp
  controller/src/telemetry/telemetry_open_metrics_exporter.cpp
  controller/src/telemetry/telemetry_operational_config.cpp
  controller/src/telemetry/telemetry_persistence_repository.cpp
  controller/src/telemetry/telemetry_persistence_schema.cpp
  controller/src/telemetry/telemetry_persistence_status_builder.cpp
  controller/src/telemetry/telemetry_pipeline_alert_builder.cpp
  controller/src/telemetry/telemetry_plane_aggregate_builder.cpp
  controller/src/telemetry/telemetry_snapshot_builder.cpp
  controller/src/telemetry/telemetry_sqlite_connection.cpp
  controller/src/telemetry/telemetry_stream_metrics_service.cpp
)


# The built-in catalog and downloadable archive share the same maintained text.
set(NAIM_MCP_SKILL_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/runtime/mcp/skills/naim-mcp")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
  "${NAIM_MCP_SKILL_ROOT}/SKILL.md"
  "${NAIM_MCP_SKILL_ROOT}/references/training.md")
file(READ "${NAIM_MCP_SKILL_ROOT}/SKILL.md" NAIM_MCP_SKILL_CONTENT)
file(READ "${NAIM_MCP_SKILL_ROOT}/references/training.md" NAIM_MCP_TRAINING_CONTENT)
# Skills Factory stores one content field, so resolve the archive reference here.
string(REPLACE "[training.md](references/training.md)" "the Training graphs section below"
  NAIM_MCP_SKILL_CONTENT "${NAIM_MCP_SKILL_CONTENT}")
configure_file(controller/include/skills/mcp_common_skill.h.in
  "${CMAKE_CURRENT_BINARY_DIR}/generated/skills/mcp_common_skill.h" @ONLY)

add_executable(
  naim-controller
  controller/src/auth/auth_http_service.cpp
  controller/src/auth/auth_http_support.cpp
  controller/src/auth/auth_payload_service.cpp
  controller/src/auth/auth_support_service.cpp
  controller/src/auth/webauthn_service.cpp
  controller/src/host/host_assignment_reconciliation_service.cpp
  controller/src/observation/plane_observation_matcher.cpp
  controller/src/scheduler/assignment_orchestration_service.cpp
  controller/src/bundle/bundle_cli_service.cpp
  controller/src/bundle/bundle_http_service.cpp
  controller/src/app/controller_cli.cpp
  controller/src/infra/controller_action.cpp
  controller/src/app/controller_command_line.cpp
  controller/src/app/controller_component_factory.cpp
  controller/src/app/controller_component_defaults.cpp
  controller/src/app/controller_http_component_factory.cpp
  controller/src/app/controller_plane_component_factory.cpp
  controller/src/app/controller_read_model_component_factory.cpp
  controller/src/app/controller_scheduler_component_factory.cpp
  controller/src/app/controller_component_factory_support.cpp
  controller/src/app/controller_composition_support.cpp
  controller/src/app/controller_knowledge_maintenance_service.cpp
  controller/src/app/controller_http_service_support.cpp
  controller/src/app/controller_listener_policy.cpp
  controller/src/app/controller_plane_support.cpp
  controller/src/app/controller_read_model_support.cpp
  controller/src/app/controller_route_summary_builder.cpp
  controller/src/app/controller_serve_support.cpp
  controller/src/app/controller_language_support.cpp
  controller/src/app/controller_request_context.cpp
  controller/src/app/controller_scheduler_service_factory.cpp
  controller/src/app/controller_time_support.cpp
  controller/src/notifications/mail.cpp
  controller/src/notifications/email_service.cpp
  controller/src/notifications/email_http.cpp
  controller/src/mcp/mcp_keys.cpp
  controller/src/mcp/mcp_operations.cpp
  controller/src/mcp/mcp_http.cpp
  controller/src/infra/controller_event_service.cpp
  controller/src/infra/controller_health_service.cpp
  controller/src/infra/controller_print_service.cpp
  controller/src/infra/controller_request_support.cpp
  controller/src/infra/controller_runtime_support_service.cpp
  controller/src/plane/controller_state_service.cpp
  controller/src/plane/plane_deletion_support.cpp
  controller/src/http/controller_http_server.cpp
  controller/src/http/controller_http_route_handlers.cpp
  controller/src/http/controller_http_router.cpp
  controller/src/maglev/maglev_device_http_service.cpp
  controller/src/infra/controller_network_manager.cpp
  controller/src/http/controller_http_server_support.cpp
  controller/src/http/controller_http_transport.cpp
  controller/src/http/scoped_interaction_client_cancellation.cpp
  controller/src/infra/controller_remote_client.cpp
  controller/src/plane/desired_state_policy_service.cpp
  controller/src/browsing/interaction_browsing_service.cpp
  controller/src/browsing/plane_browsing_service.cpp
  controller/src/voice/plane_voice_service.cpp
  controller/src/plane/dashboard_service.cpp
  controller/src/plane/plane_placement_payload_builder.cpp
  controller/src/plane/plane_desired_state_request_parser.cpp
  controller/src/infra/controller_ui_service.cpp
  controller/src/host/host_registry_service.cpp
  controller/src/host/hostd_http_service.cpp
  controller/src/host/hostd_session_store.cpp
  controller/src/host/hostd_http_support.cpp
  controller/src/interaction/interaction_conversation_archive_service.cpp
  controller/src/interaction/interaction_continuation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_payload_builder.cpp
  controller/src/interaction/interaction_conversation_record_builder.cpp
  controller/src/interaction/interaction_completion_policy_support.cpp
  controller/src/interaction/interaction_context_compression_service.cpp
  controller/src/interaction/interaction_contract_responder.cpp
  controller/src/interaction/interaction_conversation_service.cpp
  controller/src/interaction/interaction_public_response.cpp
  controller/src/interaction/interaction_http_service.cpp
  controller/src/interaction/interaction_http_executor_factory.cpp
  controller/src/interaction/interaction_http_support.cpp
  controller/src/interaction/interaction_model_identity_builder.cpp
  controller/src/interaction/interaction_payload_builder.cpp
  controller/src/interaction/provided_context_policy.cpp
  controller/src/interaction/interaction_request_contract_support.cpp
  controller/src/interaction/interaction_request_identity_support.cpp
  controller/src/interaction/interaction_request_payload_support.cpp
  controller/src/interaction/interaction_replica_group_summary_builder.cpp
  controller/src/interaction/interaction_runtime_text_support.cpp
  controller/src/interaction/interaction_sse_frame_builder.cpp
  controller/src/interaction/interaction_stream_http_error_response_builder.cpp
  controller/src/interaction/interaction_stream_http_request_preparation_service.cpp
  controller/src/interaction/interaction_text_post_processor.cpp
  controller/src/interaction/interaction_upstream_event_parser.cpp
  controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
  controller/src/interaction/interaction_runtime_request_codec.cpp
  controller/src/interaction/interaction_runtime_support_service.cpp
  controller/src/interaction/interaction_service.cpp
  controller/src/knowledge/knowledge_vault_http_service.cpp
  controller/src/knowledge/knowledge_vault_service.cpp
  controller/src/knowledge/knowledge_vault_service_repository.cpp
  controller/src/model/model_library_http_service.cpp
  controller/src/model/model_library_http_support.cpp
  controller/src/model/model_conversion_service.cpp
  controller/src/model/model_library_node_placement.cpp
  controller/src/model/model_library_service.cpp
    controller/src/model/model_library_metadata.cpp
  controller/src/model/model_library_support.cpp
  controller/src/training/training_progress_store.cpp
  controller/src/training/training_service.cpp
  controller/src/training/training_storage_lifecycle.cpp
  controller/src/training/training_storage_service.cpp
  controller/src/training/training_upload_service.cpp
  controller/src/training/training_uploads.cpp
  controller/src/training/training_budget.cpp
  controller/src/training/training_controller_link.cpp
  controller/src/training/training_controller_checks.cpp
  controller/src/training/training_controller_http.cpp
  controller/src/training/training_controller_transport.cpp
  controller/src/training/training_artifacts.cpp
    controller/src/training/training_artifact_cleanup.cpp
  controller/src/training/training_recovery.cpp
  controller/src/training/training_native_artifacts.cpp
  controller/src/training/training_budget_service.cpp
  controller/src/training/training_credentials.cpp
  controller/src/training/training_workflow.cpp
  controller/src/training/training_executor_contract.cpp
  controller/src/training/training_report_reuse.cpp
  controller/src/plane/plane_http_service.cpp
  controller/src/plane/plane_http_support.cpp
  controller/src/plane/plane_dashboard_skills_summary_service.cpp
  controller/src/plane/plane_lifecycle_support.cpp
  controller/src/plane/plane_mutation_service.cpp
  controller/src/plane/plane_realization_service.cpp
  controller/src/plane/plane_registry_query_support.cpp
  controller/src/plane/plane_registry_service.cpp
  controller/src/plane/plane_state_presentation_support.cpp
  controller/src/protocol/protocol_registry_service.cpp
  controller/src/read_model/read_model_cli_service.cpp
  controller/src/read_model/read_model_http_service.cpp
  controller/src/read_model/read_model_http_support.cpp
  controller/src/read_model/read_model_service.cpp
  controller/src/app/remote_controller_cli_service.cpp
  controller/src/scheduler/scheduler_cli_service.cpp
  controller/src/scheduler/scheduler_domain_service.cpp
  controller/src/scheduler/scheduler_domain_support.cpp
  controller/src/scheduler/scheduler_execution_dependencies.cpp
  controller/src/scheduler/scheduler_execution_support.cpp
  controller/src/scheduler/scheduler_http_service.cpp
  controller/src/scheduler/scheduler_view_service.cpp
  controller/src/plane/plane_service.cpp
  controller/src/skills/plane_skill_contextual_resolver_service.cpp
  controller/src/skills/plane_skill_catalog_service.cpp
  controller/src/skills/plane_skills_target_resolver.cpp
  controller/src/skills/plane_skills_service.cpp
  controller/src/skills/skills_factory_http_service.cpp
  controller/src/skills/skills_factory_service.cpp
  controller/src/scheduler/scheduler_service.cpp
  controller/src/read_model/state_aggregate_loader.cpp
  ${NAIM_CONTROLLER_TELEMETRY_SOURCES}
  controller/src/web/web_ui_service.cpp
  controller/src/app/controller_app.cpp
  controller/src/app/controller_composition_root.cpp
  controller/src/main.cpp
)
if(NAIM_FEATURE_DELEGATION)
  target_sources(
    naim-controller
    PRIVATE
      controller/src/communication/communication_http_service.cpp
      controller/src/app/controller_connector_service.cpp
      controller/src/delegation/task_delegation.cpp
      controller/src/delegation/task_delegation_http.cpp
  )
  target_compile_definitions(naim-controller PRIVATE NAIM_FEATURE_DELEGATION=1)
endif()
target_include_directories(naim-controller PRIVATE controller/include "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_link_libraries(naim-controller PRIVATE naim-common CURL::libcurl OpenSSL::Crypto RocksDB::rocksdb Boost::json nlohmann_json_schema_validator::validator)
if(TARGET zstd::libzstd_shared)
  target_link_libraries(naim-controller PRIVATE zstd::libzstd_shared)
elseif(TARGET zstd::libzstd_static)
  target_link_libraries(naim-controller PRIVATE zstd::libzstd_static)
endif()
target_compile_definitions(
  naim-controller
  PRIVATE
    NAIM_LLAMA_CPP_SOURCE_TREE="${llama_cpp_SOURCE_DIR}"
    NAIM_LLAMA_CPP_RUNTIME_OUTPUT_DIR="${CMAKE_RUNTIME_OUTPUT_DIRECTORY}"
)
if(NAIM_CONTROLLER_BUILD_LLAMA_QUANTIZE AND TARGET llama-quantize)
  add_dependencies(naim-controller llama-quantize)
endif()
if(WIN32)
  target_link_libraries(naim-controller PRIVATE ws2_32)
endif()
naim_enable_strict_warnings(naim-controller)

target_link_libraries(naim-common PUBLIC LibArchive::LibArchive)

add_executable(
  naim-hostd
  hostd/src/app/hostd_composition_root.cpp
  hostd/src/app/hostd_service_component_factory.cpp
  hostd/src/app/hostd_support_component_factory.cpp
  hostd/src/app/hostd_app_assignment_support.cpp
  hostd/src/app/hostd_app_controller_support.cpp
  hostd/src/app/hostd_app_observation_support.cpp
  hostd/src/app/hostd_bootstrap_active_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_artifact_support.cpp
  hostd/src/app/hostd_bootstrap_model_support.cpp
  hostd/src/app/hostd_bootstrap_model_support_factory.cpp
  hostd/src/app/hostd_bootstrap_transfer_support.cpp
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_compose_runtime_support.cpp
  hostd/src/app/hostd_container_name_support.cpp
  hostd/src/app/hostd_controller_transport_support.cpp
  hostd/src/app/hostd_desired_state_apply_plan_support.cpp
  hostd/src/app/hostd_desired_state_apply_support.cpp
  hostd/src/app/hostd_model_device_admission.cpp
  hostd/src/app/hostd_desired_state_display_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_disk_runtime_support.cpp
  hostd/src/app/hostd_file_support.cpp
  hostd/src/app/hostd_install_layout_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_model_status_admission.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_model_artifact_request_support.cpp
  hostd/src/app/hostd_observed_state_snapshot_builder.cpp
  hostd/src/app/hostd_post_deploy_support.cpp
  hostd/src/app/hostd_reporting_support.cpp
  hostd/src/app/hostd_repo_root_support.cpp
  hostd/src/app/hostd_runtime_http_proxy.cpp
  hostd/src/app/hostd_training_runtime_command_support.cpp
  hostd/src/app/hostd_training_gpu_lease.cpp
  hostd/src/app/hostd_training_gpu_receipts.cpp
  hostd/src/app/hostd_training_file_cache.cpp
  hostd/src/app/hostd_training_artifact_publication.cpp
  hostd/src/app/hostd_training_workspace_release.cpp
  hostd/src/app/hostd_self_update_support.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/backend/hostd_backend_factory.cpp
  hostd/src/backend/http_hostd_backend.cpp
  hostd/src/backend/local_db_hostd_backend.cpp
  hostd/src/cli/hostd_cli_command_dispatcher.cpp
  hostd/src/cli/hostd_cli_request_resolution_support.cpp
  hostd/src/observation/hostd_observation_service.cpp
  hostd/src/state_apply/hostd_assignment_lock.cpp
  hostd/src/state_apply/hostd_assignment_service.cpp
  hostd/src/state_apply/hostd_training_upload.cpp
  hostd/src/cli/hostd_cli.cpp
  hostd/src/cli/hostd_command_line.cpp
  hostd/src/config/node_config_loader.cpp
  hostd/src/main.cpp
  hostd/src/app/hostd_app.cpp
)
target_include_directories(naim-hostd PRIVATE hostd/include)
target_link_libraries(naim-hostd PRIVATE naim-common)
if(UNIX AND NOT APPLE)
  target_link_libraries(naim-hostd PRIVATE dl)
endif()
if(WIN32)
  target_link_libraries(naim-hostd PRIVATE ws2_32)
endif()
naim_enable_strict_warnings(naim-hostd)

add_executable(
  naim-node
  launcher/src/app/hostd_registration_service.cpp
  launcher/src/app/launcher_composition_root.cpp
  launcher/src/app/launcher_doctor_service.cpp
  launcher/src/cli/launcher_command_line.cpp
  launcher/src/config/generated_config_loader.cpp
  launcher/src/config/install_layout.cpp
  launcher/src/install/launcher_install_service.cpp
  launcher/src/platform/launcher_path_resolver.cpp
  launcher/src/platform/process_runner.cpp
  launcher/src/platform/signal_manager.cpp
  launcher/src/run/hostd_peer_service.cpp
  launcher/src/run/launcher_runtime_lock.cpp
  launcher/src/run/launcher_run_service.cpp
  hostd/src/app/hostd_command_support.cpp
  hostd/src/app/hostd_controller_transport_support.cpp
  hostd/src/app/hostd_desired_state_path_support.cpp
  hostd/src/app/hostd_local_runtime_state_support.cpp
  hostd/src/app/hostd_model_status_admission.cpp
  hostd/src/app/hostd_local_state_path_support.cpp
  hostd/src/app/hostd_local_state_repository.cpp
  hostd/src/app/hostd_observed_state_snapshot_builder.cpp
  hostd/src/app/hostd_training_file_cache.cpp
  hostd/src/app/hostd_reporting_support.cpp
  hostd/src/app/hostd_runtime_telemetry_support.cpp
  hostd/src/app/hostd_system_telemetry_collector.cpp
  hostd/src/backend/hostd_backend_factory.cpp
  hostd/src/backend/http_hostd_backend.cpp
  hostd/src/backend/local_db_hostd_backend.cpp
  launcher/src/main.cpp
  launcher/src/app/launcher_app.cpp
)
target_include_directories(naim-node PRIVATE launcher/include hostd/include)
target_link_libraries(naim-node PRIVATE naim-common)
if(NAIM_FEATURE_DELEGATION)
  target_compile_definitions(naim-node PRIVATE NAIM_FEATURE_DELEGATION=1)
endif()
if(UNIX AND NOT APPLE)
  target_link_libraries(naim-node PRIVATE Threads::Threads)
endif()
naim_enable_strict_warnings(naim-node)

if(NOT WIN32)
  add_executable(
    naim-devtool
    tools/devtool/src/http_client.cpp
    tools/devtool/src/main.cpp
  )
  target_include_directories(naim-devtool PRIVATE tools/devtool/include)
  target_link_libraries(
    naim-devtool
    PRIVATE
      nlohmann_json::nlohmann_json
      Threads::Threads
  )
  naim_enable_strict_warnings(naim-devtool)

  add_executable(
    naim-webgatewayd
    runtime/browsing/src/main.cpp
  )
  target_include_directories(
    naim-webgatewayd PRIVATE common/include controller/include runtime/browsing/include)
  target_link_libraries(
    naim-webgatewayd
    PRIVATE
      naim-webgateway-runtime
      naim-common
      Threads::Threads
  )
  if(NAIM_WITH_CEF)
    target_compile_definitions(naim-webgatewayd PRIVATE NAIM_WITH_CEF=1 USING_CEF_SHARED=1)
    set_target_properties(
      naim-webgatewayd
      PROPERTIES
        BUILD_RPATH "$ORIGIN;$ORIGIN/runtime-libs"
        INSTALL_RPATH "$ORIGIN;$ORIGIN/runtime-libs"
    )
    naim_stage_cef_runtime(naim-webgatewayd)
  endif()
  naim_enable_strict_warnings(naim-webgatewayd)

  add_executable(
    naim-skillsd
    controller/src/http/controller_http_server_support.cpp
    controller/src/http/controller_http_transport.cpp
    controller/src/http/scoped_interaction_client_cancellation.cpp
    controller/src/infra/controller_network_manager.cpp
    runtime/skills/src/skills_server.cpp
    runtime/skills/src/skills_store.cpp
    runtime/skills/src/main.cpp
    common/src/runtime/runtime_status.cpp
    common/src/state/sqlite_statement.cpp
  )
  target_include_directories(
    naim-skillsd PRIVATE common/include controller/include runtime/skills/include)
  target_link_libraries(
    naim-skillsd
    PRIVATE
      nlohmann_json::nlohmann_json
      unofficial::sqlite3::sqlite3
  )
  naim_enable_strict_warnings(naim-skillsd)

  add_executable(
    naim-interactiond
    controller/src/app/controller_language_support.cpp
    controller/src/http/controller_http_server_support.cpp
    controller/src/http/controller_http_transport.cpp
    controller/src/http/scoped_interaction_client_cancellation.cpp
    controller/src/infra/controller_network_manager.cpp
    controller/src/interaction/interaction_completion_policy_support.cpp
    controller/src/interaction/interaction_context_compression_service.cpp
    controller/src/interaction/interaction_conversation_payload_builder.cpp
    controller/src/interaction/interaction_model_identity_builder.cpp
    controller/src/interaction/interaction_payload_builder.cpp
    controller/src/interaction/provided_context_policy.cpp
    controller/src/interaction/interaction_request_payload_support.cpp
    controller/src/interaction/interaction_request_contract_support.cpp
    controller/src/interaction/interaction_runtime_request_codec.cpp
    controller/src/interaction/interaction_text_post_processor.cpp
    controller/src/interaction/interaction_utf8_payload_sanitizer.cpp
    controller/src/interaction/interaction_upstream_event_parser.cpp
    controller/src/skills/plane_skill_contextual_resolver_service.cpp
    controller/src/skills/plane_skills_target_resolver.cpp
    controller/src/interaction/interaction_upstream_event_parser.cpp
    runtime/interaction/src/interaction_runtime_server.cpp
    runtime/interaction/src/interaction_prompt_budget.cpp
    runtime/interaction/src/tool_disclosure_service.cpp
    runtime/interaction/src/main.cpp
  )
  target_include_directories(
    naim-interactiond PRIVATE common/include controller/include runtime/interaction/include)
  target_link_libraries(
    naim-interactiond
    PRIVATE
      naim-common
      Threads::Threads
  )
  if(WIN32)
    target_link_libraries(naim-interactiond PRIVATE ws2_32)
  endif()
  naim_enable_strict_warnings(naim-interactiond)

  add_executable(
    naim-knowledged
    controller/src/http/controller_http_server_support.cpp
    controller/src/http/controller_http_transport.cpp
    controller/src/http/scoped_interaction_client_cancellation.cpp
    controller/src/infra/controller_network_manager.cpp
    runtime/knowledge/src/knowledge_runtime_config_loader.cpp
    runtime/knowledge/src/knowledge_server.cpp
    runtime/knowledge/src/knowledge_server_signal_handler.cpp
    runtime/knowledge/src/knowledge_store_keys.cpp
    runtime/knowledge/src/knowledge_store.cpp
    runtime/knowledge/src/knowledge_client_sync_access.cpp
    runtime/knowledge/src/client_sync_record_policy.cpp
    runtime/knowledge/src/knowledge_text_processor.cpp
    runtime/knowledge/src/rocksdb_json_repository.cpp
    runtime/knowledge/src/main.cpp
  )
  target_include_directories(
    naim-knowledged PRIVATE common/include controller/include runtime/knowledge/include)
  target_link_libraries(
    naim-knowledged
    PRIVATE
      naim-common
      RocksDB::rocksdb
      Threads::Threads
  )
  if(WIN32)
    target_link_libraries(naim-knowledged PRIVATE ws2_32)
  endif()
  naim_enable_strict_warnings(naim-knowledged)

  if(NAIM_ENABLE_LLAMA_RUNTIME)
    add_executable(
      naim-inferctl
      runtime/infer/src/app/infer_command_line.cpp
      runtime/infer/src/app/infer_cli_output_support.cpp
      runtime/infer/src/app/infer_model_cache_support.cpp
      runtime/infer/src/app/infer_status_support.cpp
      runtime/infer/src/http/local_http_server.cpp
      runtime/infer/src/platform/infer_signal_service.cpp
      runtime/infer/src/runtime/infer_control_support.cpp
      runtime/infer/src/runtime/infer_prewarm_support.cpp
      runtime/infer/src/runtime/infer_prewarm_profile.cpp
      runtime/infer/src/runtime/infer_replica_support.cpp
      runtime/infer/src/runtime/llama_library_engine.cpp
      runtime/infer/src/runtime/llama_rpc_runtime.cpp
      runtime/infer/src/runtime/local_runtime.cpp
      runtime/infer/src/runtime/vllm_runtime.cpp
      runtime/infer/src/runtime/vllm_launch_argument_builder.cpp
      runtime/infer/src/infer_app.cpp
      runtime/infer/src/main.cpp
      common/src/runtime/runtime_status.cpp
    )
    target_include_directories(naim-inferctl PRIVATE common/include runtime/infer/include)
    target_include_directories(
      naim-inferctl
      BEFORE PRIVATE
        "${llama_cpp_SOURCE_DIR}/include"
        "${llama_cpp_SOURCE_DIR}/ggml/include"
    )
    target_link_libraries(
      naim-inferctl
      PRIVATE
        naim-common
        llama
    )
    naim_enable_strict_warnings(naim-inferctl)

    add_executable(
      naim-workerd
      runtime/worker/src/worker_app.cpp
      runtime/worker/src/worker_config_loader.cpp
      runtime/worker/src/worker_engine_host.cpp
      runtime/worker/src/worker_model_resolver.cpp
      runtime/worker/src/worker_signal_service.cpp
      runtime/worker/src/worker_status_service.cpp
      # runtime/worker/src/llama_library_engine.cpp
      runtime/worker/src/main.cpp
      common/src/runtime/runtime_status.cpp
    )
    target_include_directories(naim-workerd PRIVATE common/include runtime/worker/include)
    # target_include_directories(
    #   naim-workerd
    #   BEFORE PRIVATE
    #     "${llama_cpp_SOURCE_DIR}/include"
    #     "${llama_cpp_SOURCE_DIR}/ggml/include"
    # )
    target_link_libraries(
      naim-workerd
      PRIVATE
        nlohmann_json::nlohmann_json
    )

    target_link_libraries(
      naim-workerd
      PRIVATE
        llama-common # llama common library
    )

    naim_enable_strict_warnings(naim-workerd)
  endif()

  target_link_libraries(naim-node PRIVATE ${NAIM_EXTRA_DEPENDS_LIB})
  target_link_libraries(naim-hostd PRIVATE ${NAIM_EXTRA_DEPENDS_LIB})

  if(NAIM_ENABLE_VOICE_MODULE)

    configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/voice/Dockerfile")
    if(NOT NAIM_RUNTIME_BACKEND STREQUAL "vulkan")
      configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/voice-maker-deps/Dockerfile")
      configure_file_in(${PROJECT_NAME} "${CMAKE_CURRENT_SOURCE_DIR}/runtime/voice-maker/Dockerfile")
    endif()


    set(NAIM_WHISPER_CPP_GIT_TAG "v1.8.1" CACHE STRING
        "Pinned whisper.cpp release used for the NAIM voice-module runtime")
    set(NAIM_WHISPER_CPP_SOURCE_DIR "" CACHE PATH
        "Optional prepared whisper.cpp source directory for mirrored CI builds")
    include(ExternalProject)

    set(_naim_voice_module_build_dir "${CMAKE_BINARY_DIR}/runtime/voice-module-build")
    set(_naim_voice_module_output "${CMAKE_BINARY_DIR}/naim-voice-moduled")
    set(_naim_voice_module_cmake_args
        "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
        "-DNAIM_WHISPER_CPP_GIT_TAG=${NAIM_WHISPER_CPP_GIT_TAG}"
        "-DNAIM_CPP_HTTPLIB_GIT_TAG=${NAIM_CPP_HTTPLIB_GIT_TAG}"
        "-DNAIM_ENABLE_CUDA=${NAIM_ENABLE_CUDA}"
        "-DNAIM_ENABLE_VULKAN=${NAIM_ENABLE_VULKAN}"
        "-DNAIM_ENABLE_ROCM=${NAIM_ENABLE_ROCM}"

        "-DNAIM_CUDA_NATIVE=${NAIM_CUDA_NATIVE}"
        "-DNAIM_CUDA_ARCHITECTURES=${NAIM_CUDA_ARCHITECTURES}"
        "-DNAIM_CUDA_NVCC_JOBS=${NAIM_CUDA_NVCC_JOBS}"
    )
    if(CMAKE_C_COMPILER)
      list(APPEND _naim_voice_module_cmake_args "-DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}")
    endif()
    if(CMAKE_CXX_COMPILER)
      list(APPEND _naim_voice_module_cmake_args "-DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}")
    endif()
    if(CMAKE_C_COMPILER_LAUNCHER)
      list(APPEND _naim_voice_module_cmake_args
           "-DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}")
    endif()
    if(CMAKE_CXX_COMPILER_LAUNCHER)
      list(APPEND _naim_voice_module_cmake_args
           "-DCMAKE_CXX_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}")
    endif()
    if(CUDAToolkit_ROOT)
      list(APPEND _naim_voice_module_cmake_args "-DCUDAToolkit_ROOT=${CUDAToolkit_ROOT}")
    endif()
    if(CMAKE_CUDA_COMPILER)
      list(APPEND _naim_voice_module_cmake_args "-DCMAKE_CUDA_COMPILER=${CMAKE_CUDA_COMPILER}")
    endif()
    if(CMAKE_CUDA_COMPILER_LAUNCHER)
      list(APPEND _naim_voice_module_cmake_args
           "-DCMAKE_CUDA_COMPILER_LAUNCHER=${CMAKE_CUDA_COMPILER_LAUNCHER}")
    endif()
    if(NAIM_WHISPER_CPP_SOURCE_DIR)
      list(APPEND _naim_voice_module_cmake_args
           "-DNAIM_WHISPER_CPP_SOURCE_DIR=${NAIM_WHISPER_CPP_SOURCE_DIR}")
    endif()
    if(NAIM_CPP_HTTPLIB_SOURCE_DIR)
      list(APPEND _naim_voice_module_cmake_args
           "-DNAIM_CPP_HTTPLIB_SOURCE_DIR=${NAIM_CPP_HTTPLIB_SOURCE_DIR}")
    endif()

    ExternalProject_Add(
      naim-voice-module-runtime
      SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/runtime/voice"
      BINARY_DIR "${_naim_voice_module_build_dir}"
      CMAKE_ARGS ${_naim_voice_module_cmake_args}
      BUILD_ALWAYS TRUE
      BUILD_COMMAND "${CMAKE_COMMAND}" --build <BINARY_DIR> --target naim-voice-moduled
      INSTALL_COMMAND
        "${CMAKE_COMMAND}" -E copy_if_different
        "<BINARY_DIR>/naim-voice-moduled"
        "${_naim_voice_module_output}"
      BUILD_BYPRODUCTS "${_naim_voice_module_output}"
    )

    add_custom_target(
      naim-voice-module-runtime-all
      ALL
      DEPENDS naim-voice-module-runtime
    )
    unset(_naim_voice_module_cmake_args)
  endif()

endif()

if(NAIM_FEATURE_DELEGATION)
  include(cmake/connector-server.cmake)
endif()

include(cmake/tests.cmake)

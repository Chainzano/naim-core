#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source "${script_dir}/build-context.sh"

naim_resolve_build_context "${script_dir}" "$@"

naim_sync_source_mirror
naim_prepare_source_mirror_environment

if [[ "${TARGET_OS}" == "linux" && "${REPO_DIR}" == /mnt/* ]] \
  && grep -qi microsoft /proc/sys/kernel/osrelease 2>/dev/null \
  && [[ "${NAIM_ALLOW_WSL_MOUNT_BUILD:-}" != "1" ]]; then
  if [[ "${NAIM_STRICT_WSL_MOUNT_BUILD_GUARD:-}" == "1" ]]; then
    cat >&2 <<EOF
error: refusing to configure from a Windows-mounted WSL path: ${REPO_DIR}

The llama.cpp/CUDA configure step can hang in uninterruptible p9_client_rpc I/O
when the source tree is under /mnt/*. Clone or mirror the repository into the
WSL Linux filesystem, or set NAIM_ALLOW_WSL_MOUNT_BUILD=1 to bypass this guard.
EOF
    exit 2
  fi
  cat >&2 <<EOF
warning: configuring from a Windows-mounted WSL path: ${REPO_DIR}

The llama.cpp/CUDA configure step can be slow or hang in p9_client_rpc I/O when
the source tree is under /mnt/*. For release builds or repeated local deploys,
prefer a checkout inside the WSL Linux filesystem. Set
NAIM_STRICT_WSL_MOUNT_BUILD_GUARD=1 to make this warning fatal.
EOF
fi

cuda_root=""
cuda_nvcc=""
openmp_root=""
openmp_include_dir=""
openmp_library=""
: "${NAIM_ENABLE_VULKAN:=OFF}"
: "${NAIM_ENABLE_ROCM:=OFF}"
: "${NAIM_ENABLE_CUDA:=OFF}"
: "${NAIM_BACKEND_AUTO_DETECT:=OFF}"
: "${NAIM_CUDA_NATIVE:=OFF}"
: "${NAIM_CUDA_ARCHITECTURES:=}"
: "${NAIM_CUDA_NVCC_JOBS:=1}"
: "${NAIM_COMPILER_CACHE:=auto}"
: "${NAIM_LLAMA_CPP_SOURCE_DIR:=}"
: "${NAIM_WHISPER_CPP_SOURCE_DIR:=}"
: "${NAIM_CPP_HTTPLIB_SOURCE_DIR:=}"

detect_cuda_root() {
  local candidate=""
  for candidate in \
    "${CUDA_TOOLKIT_ROOT_DIR:-}" \
    "${CUDA_HOME:-}" \
    "${CUDA_PATH:-}" \
    "/usr/local/cuda-13.1" \
    "/usr/local/cuda" \
    "/usr/local/cuda-13.2" \
    "/usr/local/cuda-13.0" \
    "/usr/local/cuda-12.9" \
    "/usr/local/cuda-12.8" \
    "/usr/local/cuda-12.7" \
    "/usr/local/cuda-12.6" \
    "/usr/local/cuda-12.5" \
    "/usr/local/cuda-12.4" \
    "/usr/local/cuda-12.3" \
    "/usr/local/cuda-12.2" \
    "/usr/local/cuda-12.1" \
    "/usr/local/cuda-12.0" \
    "/usr/lib/nvidia-cuda-toolkit"; do
    if [[ -n "${candidate}" && -x "${candidate}/bin/nvcc" && -f "${candidate}/include/cuda_runtime.h" ]]; then
      cuda_root="${candidate}"
      cuda_nvcc="${candidate}/bin/nvcc"
      return 0
    fi
  done

  if command -v nvcc >/dev/null 2>&1; then
    candidate="$(dirname -- "$(dirname -- "$(readlink -f "$(command -v nvcc)")")")"
    if [[ -x "${candidate}/bin/nvcc" && -f "${candidate}/include/cuda_runtime.h" ]]; then
      cuda_root="${candidate}"
      cuda_nvcc="${candidate}/bin/nvcc"
      return 0
    fi
  fi

  return 1
}

detect_macos_openmp() {
  local candidate=""
  local root_candidates=()

  if [[ "${TARGET_OS}" != "macos" ]]; then
    return 1
  fi

  if command -v brew >/dev/null 2>&1; then
    candidate="$(brew --prefix libomp 2>/dev/null || true)"
    if [[ -n "${candidate}" ]]; then
      root_candidates+=("${candidate}")
    fi
  fi

  root_candidates+=(
    "/opt/homebrew/opt/libomp"
    "/usr/local/opt/libomp"
  )

  for candidate in "${root_candidates[@]}"; do
    if [[ -f "${candidate}/include/omp.h" ]]; then
      if [[ -f "${candidate}/lib/libomp.dylib" ]]; then
        openmp_root="${candidate}"
        openmp_include_dir="${candidate}/include"
        openmp_library="${candidate}/lib/libomp.dylib"
        return 0
      fi
      if [[ -f "${candidate}/lib/libomp.a" ]]; then
        openmp_root="${candidate}"
        openmp_include_dir="${candidate}/include"
        openmp_library="${candidate}/lib/libomp.a"
        return 0
      fi
    fi
  done

  return 1
}

if [[ "${NAIM_ENABLE_CUDA}" == "ON" ]] && detect_cuda_root; then
  export CUDA_TOOLKIT_ROOT_DIR="${cuda_root}"
  export CUDA_HOME="${cuda_root}"
  export CUDA_PATH="${cuda_root}"
  export CUDA_BIN_PATH="${cuda_root}/bin"
  export CUDACXX="${cuda_nvcc}"
elif [[ "${NAIM_ENABLE_CUDA}" == "ON" ]]; then
  echo "[cmake] CUDA toolkit is required for naim-node builds; none was found" >&2
  echo "[cmake] checked CUDA_TOOLKIT_ROOT_DIR, CUDA_HOME, CUDA_PATH, /usr/local/cuda*, and nvcc on PATH" >&2
  echo "[cmake] pass --no-cuda or set NAIM_ENABLE_CUDA=OFF to build CPU-only runtime binaries" >&2
  exit 1
else
  echo "[cmake] CUDA build disabled by NAIM_ENABLE_CUDA=OFF" >&2
fi

if detect_macos_openmp; then
  :
elif [[ "${TARGET_OS}" == "macos" ]]; then
  echo "[cmake] OpenMP runtime was not found for macOS; building without OpenMP (install with 'brew install libomp' to enable it)" >&2
fi

compiler_cache_launcher=""
case "${NAIM_COMPILER_CACHE}" in
  ""|auto|AUTO)
    if command -v ccache >/dev/null 2>&1; then
      compiler_cache_launcher="$(command -v ccache)"
    elif command -v sccache >/dev/null 2>&1; then
      compiler_cache_launcher="$(command -v sccache)"
    fi
    ;;
  OFF|off|0|false|FALSE|no|NO|none|NONE)
    compiler_cache_launcher=""
    ;;
  ccache|sccache)
    if command -v "${NAIM_COMPILER_CACHE}" >/dev/null 2>&1; then
      compiler_cache_launcher="$(command -v "${NAIM_COMPILER_CACHE}")"
    else
      echo "[cmake] requested compiler cache '${NAIM_COMPILER_CACHE}' was not found on PATH" >&2
      exit 1
    fi
    ;;
  *)
    if [[ -x "${NAIM_COMPILER_CACHE}" ]]; then
      compiler_cache_launcher="${NAIM_COMPILER_CACHE}"
    else
      echo "[cmake] NAIM_COMPILER_CACHE must be auto, off, ccache, sccache, or an executable path" >&2
      exit 1
    fi
    ;;
esac

if [[ -n "${compiler_cache_launcher}" ]]; then
  echo "[cmake] compiler cache launcher: ${compiler_cache_launcher}" >&2
else
  echo "[cmake] compiler cache launcher: disabled" >&2
fi

vcpkg_root="$("${script_dir}/find-vcpkg.sh" --root)"
vcpkg_toolchain="${vcpkg_root}/scripts/buildsystems/vcpkg.cmake"
ninja_exe="$("${script_dir}/find-ninja.sh")"
cmake_exe="$("${script_dir}/find-cmake.sh")"
extra_cmake_args=()

if [[ -n "${NAIM_CMAKE_ARGS:-}" ]]; then
  # NAIM_CMAKE_ARGS uses shell-style tokenization so callers can pass multiple -D flags.
  # shellcheck disable=SC2206
  extra_cmake_args=( ${NAIM_CMAKE_ARGS} )
fi

if [[ ! -f "${vcpkg_toolchain}" ]]; then
  echo "error: vcpkg toolchain file was not found under '${vcpkg_root}'" >&2
  exit 1
fi

mkdir -p "${BUILD_DIR}"
cache_path="${BUILD_DIR}/CMakeCache.txt"
needs_clean_reconfigure=0

if [[ -f "${cache_path}" ]]; then
  if ! grep -Fq "CMAKE_BUILD_TYPE:STRING=${BUILD_TYPE}" "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if ! grep -Fq "VCPKG_TARGET_TRIPLET:UNINITIALIZED=${VCPKG_TRIPLET}" "${cache_path}" \
    && ! grep -Fq "VCPKG_TARGET_TRIPLET:STRING=${VCPKG_TRIPLET}" "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if ! grep -Fq "CMAKE_TOOLCHAIN_FILE:FILEPATH=${vcpkg_toolchain}" "${cache_path}" \
    && ! grep -Fq "CMAKE_TOOLCHAIN_FILE:PATH=${vcpkg_toolchain}" "${cache_path}" \
    && ! grep -Fq "CMAKE_TOOLCHAIN_FILE:STRING=${vcpkg_toolchain}" "${cache_path}" \
    && ! grep -Fq "CMAKE_TOOLCHAIN_FILE:UNINITIALIZED=${vcpkg_toolchain}" "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if [[ -n "${cuda_root}" ]]; then
    if ! grep -Fq "CUDAToolkit_ROOT:UNINITIALIZED=${cuda_root}" "${cache_path}" \
      && ! grep -Fq "CUDAToolkit_ROOT:PATH=${cuda_root}" "${cache_path}" \
      && ! grep -Fq "CUDAToolkit_ROOT:STRING=${cuda_root}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
    if ! grep -Fq "CMAKE_CUDA_COMPILER:FILEPATH=${cuda_nvcc}" "${cache_path}" \
      && ! grep -Fq "CMAKE_CUDA_COMPILER:UNINITIALIZED=${cuda_nvcc}" "${cache_path}" \
      && ! grep -Fq "CMAKE_CUDA_COMPILER:STRING=${cuda_nvcc}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
    if ! grep -Fq "NAIM_CUDA_NATIVE:BOOL=${NAIM_CUDA_NATIVE}" "${cache_path}" \
      && ! grep -Fq "NAIM_CUDA_NATIVE:UNINITIALIZED=${NAIM_CUDA_NATIVE}" "${cache_path}" \
      && ! grep -Fq "NAIM_CUDA_NATIVE:STRING=${NAIM_CUDA_NATIVE}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
    if ! grep -Fq "NAIM_CUDA_ARCHITECTURES:STRING=${NAIM_CUDA_ARCHITECTURES}" "${cache_path}" \
      && ! grep -Fq "NAIM_CUDA_ARCHITECTURES:UNINITIALIZED=${NAIM_CUDA_ARCHITECTURES}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
    if ! grep -Fq "NAIM_CUDA_NVCC_JOBS:STRING=${NAIM_CUDA_NVCC_JOBS}" "${cache_path}" \
      && ! grep -Fq "NAIM_CUDA_NVCC_JOBS:UNINITIALIZED=${NAIM_CUDA_NVCC_JOBS}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
  else
    if grep -Eq '^CUDAToolkit_ROOT:(UNINITIALIZED|PATH|STRING)=' "${cache_path}" \
      || grep -Eq '^CMAKE_CUDA_COMPILER:(FILEPATH|UNINITIALIZED|STRING)=' "${cache_path}" \
      || grep -Fq 'GGML_CUDA:BOOL=ON' "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
  fi
  if [[ -n "${openmp_root}" ]]; then
    if ! grep -Fq "OpenMP_ROOT:UNINITIALIZED=${openmp_root}" "${cache_path}" \
      && ! grep -Fq "OpenMP_ROOT:PATH=${openmp_root}" "${cache_path}" \
      && ! grep -Fq "OpenMP_ROOT:STRING=${openmp_root}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
    if ! grep -Fq "OpenMP_C_INCLUDE_DIR:PATH=${openmp_include_dir}" "${cache_path}" \
      && ! grep -Fq "OpenMP_C_INCLUDE_DIR:STRING=${openmp_include_dir}" "${cache_path}" \
      && ! grep -Fq "OpenMP_C_INCLUDE_DIR:UNINITIALIZED=${openmp_include_dir}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
    if ! grep -Fq "OpenMP_CXX_INCLUDE_DIR:PATH=${openmp_include_dir}" "${cache_path}" \
      && ! grep -Fq "OpenMP_CXX_INCLUDE_DIR:STRING=${openmp_include_dir}" "${cache_path}" \
      && ! grep -Fq "OpenMP_CXX_INCLUDE_DIR:UNINITIALIZED=${openmp_include_dir}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
    if ! grep -Fq "OpenMP_libomp_LIBRARY:FILEPATH=${openmp_library}" "${cache_path}" \
      && ! grep -Fq "OpenMP_libomp_LIBRARY:PATH=${openmp_library}" "${cache_path}" \
      && ! grep -Fq "OpenMP_libomp_LIBRARY:STRING=${openmp_library}" "${cache_path}" \
      && ! grep -Fq "OpenMP_libomp_LIBRARY:UNINITIALIZED=${openmp_library}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
  fi
  if ! grep -Fq "CMAKE_GENERATOR:INTERNAL=Ninja" "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if ! grep -Fq "CMAKE_MAKE_PROGRAM:FILEPATH=${ninja_exe}" "${cache_path}" \
    && ! grep -Fq "CMAKE_MAKE_PROGRAM:UNINITIALIZED=${ninja_exe}" "${cache_path}" \
    && ! grep -Fq "CMAKE_MAKE_PROGRAM:STRING=${ninja_exe}" "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if ! grep -Fq "NAIM_ENABLE_CUDA:BOOL=${NAIM_ENABLE_CUDA}" "${cache_path}" \
    && ! grep -Fq "NAIM_ENABLE_CUDA:UNINITIALIZED=${NAIM_ENABLE_CUDA}" "${cache_path}" \
    && ! grep -Fq "NAIM_ENABLE_CUDA:STRING=${NAIM_ENABLE_CUDA}" "${cache_path}"; then
      needs_clean_reconfigure=1
  fi
  if ! grep -Fq "NAIM_BACKEND_AUTO_DETECT:BOOL=${NAIM_BACKEND_AUTO_DETECT}" "${cache_path}" \
    && ! grep -Fq "NAIM_BACKEND_AUTO_DETECT:UNINITIALIZED=${NAIM_BACKEND_AUTO_DETECT}" "${cache_path}" \
    && ! grep -Fq "NAIM_BACKEND_AUTO_DETECT:STRING=${NAIM_BACKEND_AUTO_DETECT}" "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if [[ -n "${NAIM_LLAMA_CPP_SOURCE_DIR}" ]]; then
    if ! grep -Fq "NAIM_LLAMA_CPP_SOURCE_DIR:PATH=${NAIM_LLAMA_CPP_SOURCE_DIR}" "${cache_path}" \
      && ! grep -Fq "NAIM_LLAMA_CPP_SOURCE_DIR:STRING=${NAIM_LLAMA_CPP_SOURCE_DIR}" "${cache_path}" \
      && ! grep -Fq "NAIM_LLAMA_CPP_SOURCE_DIR:UNINITIALIZED=${NAIM_LLAMA_CPP_SOURCE_DIR}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
  elif grep -Eq '^NAIM_LLAMA_CPP_SOURCE_DIR:(PATH|STRING|UNINITIALIZED)=[^[:space:]]+' "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if [[ -n "${NAIM_WHISPER_CPP_SOURCE_DIR}" ]]; then
    if ! grep -Fq "NAIM_WHISPER_CPP_SOURCE_DIR:PATH=${NAIM_WHISPER_CPP_SOURCE_DIR}" "${cache_path}" \
      && ! grep -Fq "NAIM_WHISPER_CPP_SOURCE_DIR:STRING=${NAIM_WHISPER_CPP_SOURCE_DIR}" "${cache_path}" \
      && ! grep -Fq "NAIM_WHISPER_CPP_SOURCE_DIR:UNINITIALIZED=${NAIM_WHISPER_CPP_SOURCE_DIR}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
  elif grep -Eq '^NAIM_WHISPER_CPP_SOURCE_DIR:(PATH|STRING|UNINITIALIZED)=[^[:space:]]+' "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
  if [[ -n "${NAIM_CPP_HTTPLIB_SOURCE_DIR}" ]]; then
    if ! grep -Fq "NAIM_CPP_HTTPLIB_SOURCE_DIR:PATH=${NAIM_CPP_HTTPLIB_SOURCE_DIR}" "${cache_path}" \
      && ! grep -Fq "NAIM_CPP_HTTPLIB_SOURCE_DIR:STRING=${NAIM_CPP_HTTPLIB_SOURCE_DIR}" "${cache_path}" \
      && ! grep -Fq "NAIM_CPP_HTTPLIB_SOURCE_DIR:UNINITIALIZED=${NAIM_CPP_HTTPLIB_SOURCE_DIR}" "${cache_path}"; then
      needs_clean_reconfigure=1
    fi
  elif grep -Eq '^NAIM_CPP_HTTPLIB_SOURCE_DIR:(PATH|STRING|UNINITIALIZED)=[^[:space:]]+' "${cache_path}"; then
    needs_clean_reconfigure=1
  fi
fi

if [[ "${needs_clean_reconfigure}" == "1" ]]; then
  echo "[cmake] cache settings changed; recreating ${BUILD_DIR}" >&2
  "${cmake_exe}" -E rm -f "${cache_path}"
  "${cmake_exe}" -E remove_directory "${BUILD_DIR}/CMakeFiles"
fi

voice_module_cache_path="${BUILD_DIR}/runtime/voice-module-build/CMakeCache.txt"
if [[ "${NAIM_ENABLE_CUDA}" == "ON" && -f "${voice_module_cache_path}" ]]; then
  if ! grep -Fq "NAIM_CUDA_ARCHITECTURES:STRING=${NAIM_CUDA_ARCHITECTURES}" "${voice_module_cache_path}" \
    && ! grep -Fq "NAIM_CUDA_ARCHITECTURES:UNINITIALIZED=${NAIM_CUDA_ARCHITECTURES}" "${voice_module_cache_path}" \
    && ! grep -Fq "CMAKE_CUDA_ARCHITECTURES:STRING=${NAIM_CUDA_ARCHITECTURES}" "${voice_module_cache_path}"; then
    echo "[cmake] voice-module CUDA architecture cache changed; recreating nested voice-module configure state" >&2
    "${cmake_exe}" -E rm -f "${voice_module_cache_path}"
    "${cmake_exe}" -E remove_directory "${BUILD_DIR}/runtime/voice-module-build/CMakeFiles"
    find "${BUILD_DIR}/runtime" -path '*voice-module-runtime*stamp*' -type f -name '*configure*' -delete 2>/dev/null || true
  fi
elif [[ "${NAIM_ENABLE_CUDA}" != "ON" && -f "${voice_module_cache_path}" ]]; then
  if grep -Fq 'GGML_CUDA:BOOL=ON' "${voice_module_cache_path}"; then
    echo "[cmake] voice-module CUDA cache found for non-CUDA build; recreating nested voice-module configure state" >&2
    "${cmake_exe}" -E rm -f "${voice_module_cache_path}"
    "${cmake_exe}" -E remove_directory "${BUILD_DIR}/runtime/voice-module-build/CMakeFiles"
    find "${BUILD_DIR}/runtime" -path '*voice-module-runtime*stamp*' -type f -name '*configure*' -delete 2>/dev/null || true
  fi
fi

cmake_args=(
  -S "${REPO_DIR}"
  -B "${BUILD_DIR}"
  -G Ninja
  -DCMAKE_BUILD_TYPE="${BUILD_TYPE}"
  -DCMAKE_MAKE_PROGRAM="${ninja_exe}"
  -DCMAKE_TOOLCHAIN_FILE="${vcpkg_toolchain}"
  -DVCPKG_TARGET_TRIPLET="${VCPKG_TRIPLET}"
)

if [[ "${TARGET_OS}" == "linux" ]]; then
  cmake_args+=("-DNAIM_ENABLE_CEF_BROWSING=${NAIM_ENABLE_CEF_BROWSING:-ON}")
fi
# Only the pinned Linux CUDA runtime uses the b13710 scheduler by default.
# Preserve explicit flags in extra_cmake_args and skip alternative backends.
if [[ "$TARGET_OS" == linux && "$NAIM_ENABLE_CUDA" == ON &&
      "$NAIM_ENABLE_VULKAN" != ON && "$NAIM_ENABLE_ROCM" != ON &&
      "${NAIM_CMAKE_ARGS:-}" != *NAIM_LLAMA_CPP_GIT_* &&
      "${NAIM_CMAKE_ARGS:-}" != *NAIM_ENABLE_LLAMA_RUNTIME=OFF* ]]; then
  cmake_args+=("-DNAIM_LLAMA_CPP_ADAPTIVE_SCHEDULING=ON")
fi
cmake_args+=("-DNAIM_ENABLE_CUDA=${NAIM_ENABLE_CUDA}")
cmake_args+=("-DNAIM_BACKEND_AUTO_DETECT=${NAIM_BACKEND_AUTO_DETECT}")
cmake_args+=("-DNAIM_ENABLE_VULKAN=${NAIM_ENABLE_VULKAN}")
cmake_args+=("-DNAIM_ENABLE_ROCM=${NAIM_ENABLE_ROCM}")
if [[ -n "${NAIM_LLAMA_CPP_SOURCE_DIR}" ]]; then
  cmake_args+=("-DNAIM_LLAMA_CPP_SOURCE_DIR=${NAIM_LLAMA_CPP_SOURCE_DIR}")
fi
if [[ -n "${NAIM_WHISPER_CPP_SOURCE_DIR}" ]]; then
  cmake_args+=("-DNAIM_WHISPER_CPP_SOURCE_DIR=${NAIM_WHISPER_CPP_SOURCE_DIR}")
fi
if [[ -n "${NAIM_CPP_HTTPLIB_SOURCE_DIR}" ]]; then
  cmake_args+=("-DNAIM_CPP_HTTPLIB_SOURCE_DIR=${NAIM_CPP_HTTPLIB_SOURCE_DIR}")
fi

cmake_args+=("-DCMAKE_C_COMPILER_LAUNCHER=${compiler_cache_launcher}")
cmake_args+=("-DCMAKE_CXX_COMPILER_LAUNCHER=${compiler_cache_launcher}")
if [[ -n "${compiler_cache_launcher}" ]]; then
  cmake_args+=("-DCCACHE_ENABLED=OFF")
fi
if [[ "${NAIM_ENABLE_CUDA}" == "ON" ]]; then
  cmake_args+=("-DCUDAToolkit_ROOT=${cuda_root}")
  cmake_args+=("-DCMAKE_CUDA_COMPILER=${cuda_nvcc}")
  cmake_args+=("-DCMAKE_CUDA_COMPILER_LAUNCHER=${compiler_cache_launcher}")
  cmake_args+=("-DNAIM_CUDA_NATIVE=${NAIM_CUDA_NATIVE}")
  cmake_args+=("-DNAIM_CUDA_ARCHITECTURES=${NAIM_CUDA_ARCHITECTURES}")
  cmake_args+=("-DNAIM_CUDA_NVCC_JOBS=${NAIM_CUDA_NVCC_JOBS}")
else
  cmake_args+=("-DGGML_CUDA=OFF")
fi
if [[ -n "${openmp_root}" ]]; then
  cmake_args+=(
    "-DOpenMP_ROOT=${openmp_root}"
    "-DOpenMP_C_INCLUDE_DIR=${openmp_include_dir}"
    "-DOpenMP_CXX_INCLUDE_DIR=${openmp_include_dir}"
    "-DOpenMP_libomp_LIBRARY=${openmp_library}"
  )
fi
if [[ -n "${NAIM_CMAKE_ARGS:-}" ]]; then
  # shellcheck disable=SC2206
  extra_cmake_args=(${NAIM_CMAKE_ARGS})
  cmake_args+=("${extra_cmake_args[@]}")
fi

(
  cd "${REPO_DIR}"
  "${cmake_exe}" "${cmake_args[@]}"
)

expect_cache_value() {
  local key="$1"
  local expected="$2"
  local actual=""

  actual="$(grep -E "^${key}:[^=]+=" "${cache_path}" | tail -n 1 | sed 's/^[^=]*=//' || true)"
  if [[ "${actual}" != "${expected}" ]]; then
    echo "[cmake] ${key} cache mismatch: expected '${expected}', got '${actual}'" >&2
    return 1
  fi
}

expect_cache_value "NAIM_ENABLE_CUDA" "${NAIM_ENABLE_CUDA}"
expect_cache_value "NAIM_BACKEND_AUTO_DETECT" "${NAIM_BACKEND_AUTO_DETECT}"
if [[ "${NAIM_ENABLE_CUDA}" == "ON" ]]; then
  expect_cache_value "NAIM_CUDA_ARCHITECTURES" "${NAIM_CUDA_ARCHITECTURES}"
  expect_cache_value "NAIM_CUDA_NVCC_JOBS" "${NAIM_CUDA_NVCC_JOBS}"
fi
if [[ -n "${NAIM_LLAMA_CPP_SOURCE_DIR}" ]]; then
  expect_cache_value "NAIM_LLAMA_CPP_SOURCE_DIR" "${NAIM_LLAMA_CPP_SOURCE_DIR}"
fi
if [[ -n "${NAIM_WHISPER_CPP_SOURCE_DIR}" ]]; then
  expect_cache_value "NAIM_WHISPER_CPP_SOURCE_DIR" "${NAIM_WHISPER_CPP_SOURCE_DIR}"
fi
if [[ -n "${NAIM_CPP_HTTPLIB_SOURCE_DIR}" ]]; then
  expect_cache_value "NAIM_CPP_HTTPLIB_SOURCE_DIR" "${NAIM_CPP_HTTPLIB_SOURCE_DIR}"
fi

echo "${BUILD_DIR}"

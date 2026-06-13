#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source "${script_dir}/build-context.sh"

naim_resolve_build_context "${script_dir}" "$@"

cmake_exe="$("${script_dir}/find-cmake.sh")"
build_jobs="${NAIM_BUILD_JOBS:-}"

if [[ -z "${build_jobs}" ]]; then
  if command -v nproc >/dev/null 2>&1; then
    build_jobs="$(nproc)"
  elif [[ "$(uname -s)" == "Darwin" ]]; then
    build_jobs="$(sysctl -n hw.ncpu 2>/dev/null || true)"
  fi
fi

"${script_dir}/configure-build.sh" "${TARGET_OS}" "${TARGET_ARCH}" "${BUILD_TYPE}" >/dev/null
if [[ -n "${build_jobs}" ]]; then
  if [[ ! "${build_jobs}" =~ ^[1-9][0-9]*$ ]]; then
    echo "error: NAIM_BUILD_JOBS must be a positive integer, got '${build_jobs}'" >&2
    exit 1
  fi
  echo "[build] cmake build jobs=${build_jobs}" >&2
  "${cmake_exe}" --build "${BUILD_DIR}" --parallel "${build_jobs}"
else
  echo "[build] cmake build jobs=generator-default" >&2
  "${cmake_exe}" --build "${BUILD_DIR}"
fi

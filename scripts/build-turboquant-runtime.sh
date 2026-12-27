#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "${script_dir}/.." && pwd)"
source "${script_dir}/build-context.sh"

naim_resolve_build_context "${script_dir}" "$@"

thetom_repo="${NAIM_TURBOQUANT_LLAMA_REPO:-https://github.com/TheTom/llama-cpp-turboquant.git}"
thetom_ref="${NAIM_TURBOQUANT_LLAMA_REF:-a62320c2c1366b7b78c6692598f68c7390db7488}"
source_dir="${NAIM_TURBOQUANT_LLAMA_SOURCE_DIR:-${repo_root}/var/turboquant/llama-cpp-turboquant}"
build_root="${NAIM_TURBOQUANT_BUILD_ROOT:-${repo_root}/build-turboquant}"
jobs="${NAIM_TURBOQUANT_BUILD_JOBS:-6}"
source_prepared="${NAIM_TURBOQUANT_LLAMA_SOURCE_DIR_PREPARED:-0}"

if [[ -z "${NAIM_TURBOQUANT_LLAMA_SOURCE_DIR:-}" ]]; then
  default_mirror="/mnt/demo-volume/naim/deps/src/llama-cpp-turboquant/${thetom_ref}"
  if [[ -d "${default_mirror}/.git" && -f "${default_mirror}/CMakeLists.txt" ]]; then
    source_dir="${default_mirror}"
    source_prepared="1"
  fi
fi

if [[ "${source_prepared}" == "1" ]]; then
  if [[ ! -d "${source_dir}/.git" || ! -f "${source_dir}/CMakeLists.txt" ]]; then
    echo "error: prepared TurboQuant source is invalid: ${source_dir}" >&2
    exit 1
  fi
else
  if [[ ! -d "${source_dir}/.git" ]]; then
    mkdir -p "$(dirname -- "${source_dir}")"
    git clone "${thetom_repo}" "${source_dir}"
  fi

  git -C "${source_dir}" fetch --tags origin
  git -C "${source_dir}" checkout --detach "${thetom_ref}"
fi

export NAIM_BUILD_ROOT="${build_root}"
export NAIM_LLAMA_CPP_SOURCE_DIR="${source_dir}"
export NAIM_CMAKE_ARGS="${NAIM_CMAKE_ARGS:-} -DNAIM_LLAMA_CPP_SOURCE_DIR=${source_dir}"
# This fork cannot use the b13710 scheduler, even if a previous configure enabled it.
export NAIM_CMAKE_ARGS="${NAIM_CMAKE_ARGS} -DNAIM_LLAMA_CPP_ADAPTIVE_SCHEDULING=OFF"
turboquant_build_dir="${build_root}/${TARGET_OS}/${TARGET_ARCH}"

"${script_dir}/configure-build.sh" "${TARGET_OS}" "${TARGET_ARCH}" "${BUILD_TYPE}" >/dev/null
"$("${script_dir}/find-cmake.sh")" --build "${turboquant_build_dir}" --target llama-server -j "${jobs}"

printf '%s\n' "${thetom_ref}" > "${turboquant_build_dir}/.turboquant-ref"
git -C "${source_dir}" rev-parse HEAD > "${turboquant_build_dir}/.turboquant-commit"

echo "turboquant runtime ready: ${turboquant_build_dir}"

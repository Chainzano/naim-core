#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "${script_dir}/.." && pwd)"
source "${script_dir}/build-context.sh"

read -r detected_target_os detected_target_arch < <(naim_detect_host_target "${script_dir}")
runtime_target_os="${NAIM_RUNTIME_TARGET_OS:-${detected_target_os}}"
runtime_target_arch="${NAIM_RUNTIME_TARGET_ARCH:-${detected_target_arch}}"

if [[ "${runtime_target_os}" != "linux" ]]; then
  cat >&2 <<EOF
error: WebGateway runtime images require Linux binaries, but the detected build target is ${runtime_target_os}/${runtime_target_arch}

Run this script on a Linux host, or set NAIM_RUNTIME_TARGET_OS=linux and
NAIM_RUNTIME_TARGET_ARCH=<x64|arm64> on a Linux builder that can build that target.
EOF
  exit 1
fi

default_build_dir="$("${script_dir}/print-build-dir.sh" "${runtime_target_os}" "${runtime_target_arch}")"
build_dir="${1:-${default_build_dir}}"
image_tag="${2:-naim/webgateway-runtime:dev}"
base_image="${3:-naim/base-runtime:dev}"
jobs="${NAIM_BUILD_JOBS:-8}"
artifact_root="build/${runtime_target_os}/${runtime_target_arch}"

declare -a docker_cmd

resolve_docker() {
  if command -v docker >/dev/null 2>&1 && docker version >/dev/null 2>&1; then
    docker_cmd=(docker)
    return 0
  fi

  if command -v sudo >/dev/null 2>&1 && sudo -n docker version >/dev/null 2>&1; then
    docker_cmd=(sudo -n docker)
    return 0
  fi

  local windows_docker="/mnt/c/Program Files/Docker/Docker/resources/bin/docker.exe"
  if [[ -x "${windows_docker}" ]] && "${windows_docker}" version >/dev/null 2>&1; then
    docker_cmd=("${windows_docker}")
    return 0
  fi

  echo "error: no working Docker CLI found" >&2
  return 1
}

resolve_docker

if [[ ! -d "${build_dir}" ]]; then
  echo "error: build directory not found: ${build_dir}" >&2
  exit 1
fi

copy_build_artifact() {
  local source_path="$1"
  local destination_path="$2"
  if [[ ! -e "${source_path}" ]]; then
    echo "error: required WebGateway runtime artifact not found: ${source_path}" >&2
    exit 1
  fi

  if [[ -d "${source_path}" ]]; then
    mkdir -p "$(dirname -- "${destination_path}")"
    cp -R "${source_path}" "${destination_path}"
  else
    mkdir -p "$(dirname -- "${destination_path}")"
    cp -p "${source_path}" "${destination_path}"
  fi
}

cmake -S "${repo_root}" -B "${build_dir}" -DNAIM_ENABLE_CEF_BROWSING=ON
cmake --build "${build_dir}" --target naim-webgatewayd -j "${jobs}"

mkdir -p "${repo_root}/var"
stage_root="$(mktemp -d "${repo_root}/var/webgateway-runtime-image.XXXXXX")"
trap 'rm -rf "${stage_root}"' EXIT

mkdir -p "${stage_root}/runtime" "${stage_root}/${artifact_root}"
cp -R "${repo_root}/runtime/browsing" "${stage_root}/runtime/"

copy_build_artifact \
  "${build_dir}/naim-webgatewayd" \
  "${stage_root}/${artifact_root}/naim-webgatewayd"
bash "${script_dir}/stage-unicode-runtime.sh" \
  "${stage_root}/${artifact_root}/runtime-libs" "${build_dir}/naim-webgatewayd"

"${script_dir}/stage-cef-runtime.sh" "${build_dir}" "${stage_root}/${artifact_root}"

"${docker_cmd[@]}" build \
  -f "${stage_root}/runtime/browsing/Dockerfile" \
  --build-arg "NAIM_ARTIFACT_OS=${runtime_target_os}" \
  --build-arg "NAIM_ARTIFACT_ARCH=${runtime_target_arch}" \
  --build-arg "BASE_IMAGE=${base_image}" \
  -t "${image_tag}" \
  "${stage_root}"

"${script_dir}/verify-webgateway-runtime.sh" "${image_tag}" "${docker_cmd[@]}"

echo "webgateway-runtime-ready"
echo "  build_dir=${build_dir}"
echo "  image=${image_tag}"

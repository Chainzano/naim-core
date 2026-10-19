#!/usr/bin/env bash
set -euo pipefail
script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
build_dir="${1:?build directory required}"
stage_dir="${2:?stage directory required}"
if ! grep -q '^NAIM_ENABLE_CEF_BROWSING:BOOL=ON$' "${build_dir}/CMakeCache.txt"; then
  echo "error: WebGateway release requires CEF" >&2
  exit 1
fi
mkdir -p "${stage_dir}/cef"
for required in libcef.so libEGL.so libGLESv2.so icudtl.dat resources.pak chrome_100_percent.pak chrome_200_percent.pak locales; do
  if [[ ! -e "${build_dir}/${required}" ]]; then
    echo "error: missing CEF runtime artifact: ${required}" >&2
    exit 1
  fi
  bash "${script_dir}/stage-runtime-artifact.sh" "${build_dir}/${required}" "${stage_dir}/cef/"
done
for optional in chrome-sandbox libvk_swiftshader.so libvulkan.so.1 vk_swiftshader_icd.json v8_context_snapshot.bin snapshot_blob.bin swiftshader; do
  if [[ -e "${build_dir}/${optional}" ]]; then
    bash "${script_dir}/stage-runtime-artifact.sh" "${build_dir}/${optional}" "${stage_dir}/cef/"
  fi
done

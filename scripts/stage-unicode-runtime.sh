#!/usr/bin/env bash
set -euo pipefail
script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
destination="${1:?fresh runtime library directory required}"
shift
if [[ "$#" == 0 ]]; then
  echo "error: native runtime executables are required" >&2
  exit 1
fi
case "${destination}" in /*) ;; *) destination="${PWD}/${destination}" ;; esac
runtime_binaries=()
for binary in "$@"; do
  case "${binary}" in /*) runtime_binaries+=("${binary}") ;; *) runtime_binaries+=("${PWD}/${binary}") ;; esac
done
printf -v runtime_inputs '%s;' "${runtime_binaries[@]}"
cmake_exe="${NAIM_CMAKE_EXECUTABLE:-cmake}"
"${cmake_exe}" "-Ddestination=${destination}" "-Dexecutables=${runtime_inputs%;}" \
  -P "${script_dir}/stage-unicode-runtime.cmake"

#!/usr/bin/env bash
set -euo pipefail

source_path="${1:?source executable required}"
target_path="${2:?fresh target executable required}"
if [[ ! -f "${source_path}" || -e "${target_path}" || -L "${target_path}" ]]; then
  echo "error: use an existing executable and a fresh target path" >&2
  exit 1
fi
command -v patchelf >/dev/null
# Always copy. A hard link would also change the completed build artifact.
# The operator owns the installed artifact. Do not retain build-user ownership,
# group write access or special mode bits in a privileged release directory.
install -m 755 -- "${source_path}" "${target_path}"
# A release must not search writable build/dependency directories. System
# libraries use the host loader cache; private libraries stay in this bundle.
patchelf --set-rpath '$ORIGIN:$ORIGIN/runtime-libs' "${target_path}"

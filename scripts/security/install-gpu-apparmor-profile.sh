#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_profile="${1:-${script_dir}/naim-gpu-runtime.apparmor}"
target_profile="${NAIM_GPU_APPARMOR_PROFILE_PATH:-/etc/apparmor.d/naim-gpu-runtime}"

if [[ "$(uname -s)" != "Linux" ]] || [[ ! -d /sys/module/apparmor ]]; then
  exit 0
fi
if ! command -v apparmor_parser >/dev/null 2>&1; then
  echo "error: AppArmor is active but apparmor_parser is unavailable" >&2
  exit 1
fi
if [[ ! -r "${source_profile}" ]]; then
  echo "error: missing NAIM GPU AppArmor profile: ${source_profile}" >&2
  exit 1
fi

run_as_root() {
  if [[ "$(id -u)" == "0" ]]; then
    "$@"
  else
    sudo "$@"
  fi
}

run_as_root install -D -m 0644 "${source_profile}" "${target_profile}"
run_as_root apparmor_parser -r "${target_profile}"
echo "installed AppArmor profile naim-gpu-runtime"

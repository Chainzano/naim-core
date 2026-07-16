#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_profile="${1:-${script_dir}/naim-gpu-runtime.apparmor}"
target_profile="${NAIM_GPU_APPARMOR_PROFILE_PATH:-/etc/apparmor.d/naim-gpu-runtime}"
container_source_profile="${2:-${script_dir}/naim-container-runtime.apparmor}"
container_target_profile="${NAIM_CONTAINER_APPARMOR_PROFILE_PATH:-/etc/apparmor.d/naim-container-runtime}"

if [[ "$(uname -s)" != "Linux" ]] || [[ ! -d /sys/module/apparmor ]]; then
  exit 0
fi
apparmor_parser="$(command -v apparmor_parser 2>/dev/null || true)"
if [[ -z "${apparmor_parser}" ]]; then
  for candidate in /usr/sbin/apparmor_parser /sbin/apparmor_parser; do
    if [[ -x "${candidate}" ]]; then
      apparmor_parser="${candidate}"
      break
    fi
  done
fi
if [[ -z "${apparmor_parser}" ]]; then
  echo "error: AppArmor is active but apparmor_parser is unavailable" >&2
  exit 1
fi
for profile in "${source_profile}" "${container_source_profile}"; do
  [[ -r "${profile}" ]] || {
    echo "error: missing NAIM AppArmor profile: ${profile}" >&2
    exit 1
  }
done

run_as_root() {
  if [[ "$(id -u)" == "0" ]]; then
    "$@"
  else
    sudo "$@"
  fi
}

run_as_root install -D -m 0644 "${source_profile}" "${target_profile}"
run_as_root install -D -m 0644 "${container_source_profile}" "${container_target_profile}"
run_as_root "${apparmor_parser}" -r "${target_profile}"
run_as_root "${apparmor_parser}" -r "${container_target_profile}"
echo "installed AppArmor profiles naim-gpu-runtime and naim-container-runtime"

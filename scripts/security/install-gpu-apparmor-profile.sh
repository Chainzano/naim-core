#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
source_profile="${1:-${script_dir}/naim-gpu-runtime.apparmor}"
target_profile="${NAIM_GPU_APPARMOR_PROFILE_PATH:-/etc/apparmor.d/naim-gpu-runtime}"
container_source_profile="${2:-${script_dir}/naim-container-runtime.apparmor}"
container_target_profile="${NAIM_CONTAINER_APPARMOR_PROFILE_PATH:-/etc/apparmor.d/naim-container-runtime}"
skill_runner_source_profile="${script_dir}/naim-skill-runner.apparmor"
skill_runner_target_profile="${NAIM_SKILL_RUNNER_APPARMOR_PROFILE_PATH:-/etc/apparmor.d/naim-skill-runner}"
skill_runner_source_seccomp="${script_dir}/naim-skill-runner.seccomp.json"
skill_runner_target_seccomp="${NAIM_SKILL_RUNNER_SECCOMP_PROFILE_PATH:-/etc/naim/security/naim-skill-runner.seccomp.json}"

run_as_root() {
  if [[ "$(id -u)" == "0" ]]; then
    "$@"
  else
    sudo "$@"
  fi
}

if [[ "$(uname -s)" != "Linux" ]]; then
  exit 0
fi
# Docker Compose reads the seccomp profile of the skill runner from this path.
[[ -r "${skill_runner_source_seccomp}" ]] || {
  echo "error: missing NAIM seccomp profile: ${skill_runner_source_seccomp}" >&2
  exit 1
}
run_as_root install -D -m 0644 "${skill_runner_source_seccomp}" "${skill_runner_target_seccomp}"
# The folder of the module is there also when AppArmor is off.
if ! grep -qs ^Y /sys/module/apparmor/parameters/enabled; then
  echo "AppArmor is off: installed only the seccomp profile"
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
for profile in "${source_profile}" "${container_source_profile}" "${skill_runner_source_profile}"; do
  [[ -r "${profile}" ]] || {
    echo "error: missing NAIM AppArmor profile: ${profile}" >&2
    exit 1
  }
done

run_as_root install -D -m 0644 "${source_profile}" "${target_profile}"
run_as_root install -D -m 0644 "${container_source_profile}" "${container_target_profile}"
run_as_root "${apparmor_parser}" -r "${target_profile}"
run_as_root install -D -m 0644 "${skill_runner_source_profile}" "${skill_runner_target_profile}"
run_as_root "${apparmor_parser}" -r "${container_target_profile}"
run_as_root "${apparmor_parser}" -r "${skill_runner_target_profile}"
echo "installed AppArmor profiles naim-gpu-runtime, naim-container-runtime and naim-skill-runner"

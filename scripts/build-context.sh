#!/usr/bin/env bash

naim_is_build_type() {
  case "${1:-}" in
    Debug|Release|RelWithDebInfo|MinSizeRel)
      return 0
      ;;
    *)
      return 1
      ;;
  esac
}

naim_validate_build_type() {
  local build_type="${1:-}"
  if naim_is_build_type "${build_type}"; then
    return 0
  fi
  echo "error: unsupported build type '${build_type}'" >&2
  echo "supported values: Debug, Release, RelWithDebInfo, MinSizeRel" >&2
  exit 1
}

naim_normalize_on_off() {
  case "${1:-}" in
    1|ON|On|on|TRUE|True|true|YES|Yes|yes)
      printf 'ON\n'
      ;;
    0|OFF|Off|off|FALSE|False|false|NO|No|no)
      printf 'OFF\n'
      ;;
    *)
      echo "error: expected ON/OFF boolean value, got '${1:-}'" >&2
      exit 1
      ;;
  esac
}

naim_normalize_on_off_auto() {
  case "${1:-}" in
    ""|AUTO|Auto|auto)
      printf 'AUTO\n'
      ;;
    1|ON|On|on|TRUE|True|true|YES|Yes|yes)
      printf 'ON\n'
      ;;
    0|OFF|Off|off|FALSE|False|false|NO|No|no)
      printf 'OFF\n'
      ;;
    *)
      echo "error: expected ON/OFF/AUTO value, got '${1:-}'" >&2
      exit 1
      ;;
  esac
}

naim_detect_host_target() {
  local script_dir="${1}"
  "${script_dir}/detect-host-target.sh"
}

naim_host_has_nvidia_gpu() {
  if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi -L >/dev/null 2>&1; then
    return 0
  fi
  compgen -G "/proc/driver/nvidia/gpus/*/information" >/dev/null 2>&1
}

naim_host_has_cuda_toolkit() {
  local candidate=""
  for candidate in \
    "${CUDA_TOOLKIT_ROOT_DIR:-}" \
    "${CUDA_HOME:-}" \
    "${CUDA_PATH:-}" \
    "/usr/local/cuda-13.2" \
    "/usr/local/cuda-13.1" \
    "/usr/local/cuda-13.0" \
    "/usr/local/cuda" \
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
      return 0
    fi
  done
  command -v nvcc >/dev/null 2>&1
}

naim_detect_cuda_architectures() {
  local names=""
  local compute_cap=""

  if command -v nvidia-smi >/dev/null 2>&1; then
    names="$(nvidia-smi --query-gpu=name --format=csv,noheader 2>/dev/null || true)"
    compute_cap="$(nvidia-smi --query-gpu=compute_cap --format=csv,noheader 2>/dev/null | head -n1 | tr -d '[:space:]' || true)"
  fi

  if printf '%s\n' "${names}" | grep -qi 'GB10'; then
    printf '121a-real\n'
    return 0
  fi

  case "${compute_cap}" in
    12.1)
      printf '121a-real\n'
      ;;
    12.0)
      printf '120a-real\n'
      ;;
    *)
      return 1
      ;;
  esac
}

naim_is_wsl() {
  grep -qi microsoft /proc/sys/kernel/osrelease 2>/dev/null
}

naim_is_windows_mount_path() {
  [[ "${1:-}" == /mnt/* ]]
}

naim_default_cache_root() {
  if [[ -n "${NAIM_CACHE_ROOT:-}" ]]; then
    printf '%s\n' "${NAIM_CACHE_ROOT}"
    return
  fi
  if [[ -n "${XDG_CACHE_HOME:-}" ]]; then
    printf '%s\n' "${XDG_CACHE_HOME}/naim"
    return
  fi
  printf '%s\n' "${HOME:-/tmp}/.cache/naim"
}

naim_repo_path_hash() {
  printf '%s' "${1}" | sha256sum | awk '{print substr($1, 1, 16)}'
}

naim_sync_source_mirror() {
  if [[ "${NAIM_SOURCE_MIRROR_ACTIVE:-0}" != "1" ]]; then
    return
  fi
  if ! command -v rsync >/dev/null 2>&1; then
    echo "error: rsync is required for WSL source mirror builds" >&2
    echo "install rsync or set NAIM_WSL_SOURCE_MIRROR=off to build directly from the checkout" >&2
    exit 1
  fi

  mkdir -p "${NAIM_SOURCE_MIRROR_DIR}"
  echo "[build] syncing WSL source mirror" >&2
  echo "[build]   source=${NAIM_ORIGINAL_REPO_DIR}" >&2
  echo "[build]   mirror=${NAIM_SOURCE_MIRROR_DIR}" >&2

  rsync -a --delete --delete-excluded \
    --exclude '/.git/' \
    --exclude '/.local/' \
    --exclude '/build/' \
    --exclude '/build-*/' \
    --exclude '/dist/' \
    --exclude '/var/' \
    --exclude '/ui/operator-react/dist/' \
    --exclude '/ui/operator-react/node_modules/' \
    "${NAIM_ORIGINAL_REPO_DIR}/" \
    "${NAIM_SOURCE_MIRROR_DIR}/"
}

naim_drop_windows_mount_path_entries() {
  local value="${1:-}"
  local result=""
  local entry

  IFS=':' read -r -a entries <<< "${value}"
  for entry in "${entries[@]}"; do
    if [[ -z "${entry}" || "${entry}" == /mnt/* ]]; then
      continue
    fi
    if [[ -z "${result}" ]]; then
      result="${entry}"
    else
      result="${result}:${entry}"
    fi
  done

  printf '%s\n' "${result}"
}

naim_prepare_source_mirror_environment() {
  if [[ "${NAIM_SOURCE_MIRROR_ACTIVE:-0}" != "1" ]]; then
    return
  fi

  PATH="$(naim_drop_windows_mount_path_entries "${PATH:-}")"
  export PATH
}

naim_resolve_target_context() {
  local script_dir="${1}"
  shift

  local target_os=""
  local target_arch=""
  case $# in
    0)
      read -r target_os target_arch < <(naim_detect_host_target "${script_dir}")
      ;;
    2)
      target_os="${1}"
      target_arch="${2}"
      ;;
    *)
      echo "usage: $0 [<os> <arch>]" >&2
      exit 1
      ;;
  esac

  local resolved_target=""
  if ! resolved_target="$("${script_dir}/resolve-build-target.sh" "${target_os}" "${target_arch}")"; then
    exit 1
  fi
  eval "${resolved_target}"

  local repo_dir
  repo_dir="$(cd -- "${script_dir}/.." && pwd)"
  local build_root="${NAIM_BUILD_ROOT:-${repo_dir}/build}"

  NAIM_ORIGINAL_REPO_DIR="${repo_dir}"
  NAIM_SOURCE_MIRROR_ACTIVE=0
  NAIM_SOURCE_MIRROR_DIR=""
  NAIM_SOURCE_MIRROR_WORKSPACE=""

  local mirror_mode="${NAIM_WSL_SOURCE_MIRROR:-auto}"
  if [[ "${target_os}" == "linux" ]] \
    && [[ "${mirror_mode}" != "off" ]] \
    && naim_is_windows_mount_path "${repo_dir}" \
    && naim_is_wsl; then
    local cache_root
    local repo_hash
    local repo_name

    cache_root="${NAIM_WSL_BUILD_MIRROR_ROOT:-$(naim_default_cache_root)/wsl-build-mirror}"
    repo_hash="$(naim_repo_path_hash "${repo_dir}")"
    repo_name="$(basename -- "${repo_dir}")"

    NAIM_SOURCE_MIRROR_ACTIVE=1
    NAIM_SOURCE_MIRROR_WORKSPACE="${cache_root}/${repo_name}-${repo_hash}"
    NAIM_SOURCE_MIRROR_DIR="${NAIM_SOURCE_MIRROR_WORKSPACE}/src"
    build_root="${NAIM_BUILD_ROOT:-${NAIM_SOURCE_MIRROR_WORKSPACE}/build}"
    repo_dir="${NAIM_SOURCE_MIRROR_DIR}"
  fi

  TARGET_OS="${target_os}"
  TARGET_ARCH="${target_arch}"
  BUILD_DIR="${build_root}/${TARGET_OS}/${TARGET_ARCH}"
  REPO_DIR="${repo_dir}"
}

naim_resolve_build_context() {
  local script_dir="${1}"
  shift

  local build_type="${NAIM_BUILD_TYPE:-Debug}"
  local enable_cuda
  local cuda_from_auto="0"
  local detected_cuda_architectures=""
  local backend_auto_detect="${NAIM_BACKEND_AUTO_DETECT:-}"
  local -a target_args=()
  local -a positional_args=()

  enable_cuda="$(naim_normalize_on_off_auto "${NAIM_ENABLE_CUDA:-auto}")"

  while [[ $# -gt 0 ]]; do
    case "${1}" in
      --no-cuda|--cpu)
        enable_cuda="OFF"
        shift
        ;;
      --with-cuda|--cuda)
        enable_cuda="ON"
        shift
        ;;
      --)
        shift
        positional_args+=("$@")
        break
        ;;
      -h|--help)
        echo "usage: $0 [--no-cuda|--with-cuda] [<build-type>] | [--no-cuda|--with-cuda] [<os> <arch> [<build-type>]]" >&2
        exit 0
        ;;
      -*)
        echo "error: unknown argument '${1}'" >&2
        echo "usage: $0 [--no-cuda|--with-cuda] [<build-type>] | [--no-cuda|--with-cuda] [<os> <arch> [<build-type>]]" >&2
        exit 1
        ;;
      *)
        positional_args+=("${1}")
        shift
        ;;
    esac
  done

  set -- "${positional_args[@]}"

  case $# in
    0)
      ;;
    1)
      if naim_is_build_type "${1}"; then
        build_type="${1}"
      else
        echo "usage: $0 [--no-cuda|--with-cuda] [<build-type>] | [--no-cuda|--with-cuda] [<os> <arch> [<build-type>]]" >&2
        exit 1
      fi
      ;;
    2)
      target_args=("${1}" "${2}")
      ;;
    3)
      target_args=("${1}" "${2}")
      build_type="${3}"
      ;;
    *)
      echo "usage: $0 [--no-cuda|--with-cuda] [<build-type>] | [--no-cuda|--with-cuda] [<os> <arch> [<build-type>]]" >&2
      exit 1
      ;;
  esac

  naim_validate_build_type "${build_type}"
  if [[ "${#target_args[@]}" -eq 0 ]]; then
    naim_resolve_target_context "${script_dir}"
  else
    naim_resolve_target_context "${script_dir}" "${target_args[@]}"
  fi
  if [[ "${enable_cuda}" == "AUTO" ]]; then
    if [[ -z "${backend_auto_detect}" ]]; then
      backend_auto_detect="ON"
    fi
    if [[ "${TARGET_OS}" == "linux" ]] && naim_host_has_nvidia_gpu && naim_host_has_cuda_toolkit; then
      enable_cuda="ON"
      cuda_from_auto="1"
    else
      enable_cuda="OFF"
    fi
  elif [[ -z "${backend_auto_detect}" ]]; then
    backend_auto_detect="OFF"
  fi

  export NAIM_ENABLE_CUDA="${enable_cuda}"
  export NAIM_BACKEND_AUTO_DETECT="$(naim_normalize_on_off "${backend_auto_detect}")"
  if [[ "${enable_cuda}" == "ON" ]]; then
    detected_cuda_architectures=""
    if detected_cuda_architectures="$(naim_detect_cuda_architectures)"; then
      if [[ -z "${NAIM_CUDA_ARCHITECTURES:-}" ]]; then
        export NAIM_CUDA_ARCHITECTURES="${detected_cuda_architectures}"
        echo "[build] CUDA architectures auto-detected: ${NAIM_CUDA_ARCHITECTURES}" >&2
      elif [[ "${detected_cuda_architectures}" == "121a-real" && "${NAIM_CUDA_ARCHITECTURES}" == "120a-real" ]]; then
        export NAIM_CUDA_ARCHITECTURES="${detected_cuda_architectures}"
        echo "[build] CUDA architectures adjusted for GB10: ${NAIM_CUDA_ARCHITECTURES}" >&2
      fi
    fi
  fi
  if [[ "${cuda_from_auto}" == "1" && "${NAIM_CUDA_ARCHITECTURES:-}" == "121a-real" && -z "${NAIM_CUDA_NVCC_JOBS:-}" ]]; then
    export NAIM_CUDA_NVCC_JOBS=4
    echo "[build] CUDA nvcc jobs auto-selected: ${NAIM_CUDA_NVCC_JOBS}" >&2
  fi
  BUILD_TYPE="${build_type}"
}

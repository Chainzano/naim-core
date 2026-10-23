#!/usr/bin/env bash
set -euo pipefail

# English comments in code as requested
# Determine repository paths
script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "${script_dir}/.." && pwd)"

# Source build context helpers if present
if [[ -f "${script_dir}/build-context.sh" ]]; then
  source "${script_dir}/build-context.sh"
fi

declare -a docker_cmd
docker_probe_output=""

probe_docker() {
  local -a candidate=("$@")
  docker_probe_output="$("${candidate[@]}" version 2>&1)" && return 0
  return 1
}

print_docker_probe_error() {
  local label="$1"
  local output="$2"

  if [[ -z "${output}" ]]; then
    return
  fi

  echo "  ${label}:" >&2
  printf '%s\n' "${output}" | sed 's/^/    /' >&2
}

print_docker_socket_diagnostics() {
  if [[ ! -S /var/run/docker.sock ]]; then
    return
  fi

  echo "  docker socket:" >&2
  ls -ln /var/run/docker.sock 2>/dev/null | sed 's/^/    /' >&2 || true
  id 2>/dev/null | sed 's/^/    current user: /' >&2 || true
}

# Find valid Docker execution method
resolve_docker() {
  local docker_error="docker was not found on PATH"
  local sudo_error="sudo is unavailable or passwordless sudo is not configured"
  local windows_error=""
  local windows_docker="/mnt/c/Program Files/Docker/Docker/resources/bin/docker.exe"

  if command -v docker >/dev/null 2>&1; then
    if probe_docker docker; then
      docker_cmd=(docker)
      return 0
    fi
    docker_error="${docker_probe_output}"
  fi

  if command -v sudo >/dev/null 2>&1; then
    if probe_docker sudo -n docker; then
      docker_cmd=(sudo -n docker)
      return 0
    fi
    sudo_error="${docker_probe_output}"
  fi

  if [[ -x "${windows_docker}" ]]; then
    if probe_docker "${windows_docker}"; then
      docker_cmd=("${windows_docker}")
      return 0
    fi
    windows_error="${docker_probe_output}"
  else
    windows_error="${windows_docker} was not found or is not executable"
  fi

  echo "error: no usable Docker API connection is available" >&2
  echo "checked: docker, sudo -n docker, and ${windows_docker}" >&2
  print_docker_probe_error "docker" "${docker_error}"
  print_docker_probe_error "sudo -n docker" "${sudo_error}"
  print_docker_probe_error "${windows_docker}" "${windows_error}"
  print_docker_socket_diagnostics
  return 1
}

# Resolve host and build targets
if command -v naim_detect_host_target >/dev/null 2>&1; then
  read -r detected_target_os detected_target_arch < <(naim_detect_host_target "${script_dir}")
else
  detected_target_os="linux"
  detected_target_arch="x64"
fi

runtime_target_os="${NAIM_RUNTIME_TARGET_OS:-${detected_target_os}}"
runtime_target_arch="${NAIM_RUNTIME_TARGET_ARCH:-${detected_target_arch}}"
runtime_build_type="${NAIM_RUNTIME_BUILD_TYPE:-${NAIM_BUILD_TYPE:-Debug}}"

if [[ "${runtime_target_os}" != "linux" ]]; then
  cat >&2 <<EOF
error: runtime images require Linux binaries, but the detected build target is ${runtime_target_os}/${runtime_target_arch}
EOF
  exit 1
fi

resolve_docker

# Image tag positional arguments or defaults
connector_tag="${1:-naim/connector-server:dev}"
base_tag="${2:-naim/base-runtime:dev}"

# Run target configuration script if present
if [[ -x "${script_dir}/configure-build.sh" ]]; then
  "${script_dir}/configure-build.sh" "${runtime_target_os}" "${runtime_target_arch}" "${runtime_build_type}"
fi

# Determine build output directory
if [[ -x "${script_dir}/print-build-dir.sh" ]]; then
  build_dir="$("${script_dir}/print-build-dir.sh" "${runtime_target_os}" "${runtime_target_arch}")"
else
  build_dir="${repo_root}/build/${runtime_target_os}/${runtime_target_arch}"
fi

# The connector server is part of the (experimental) NAIM_FEATURE_DELEGATION.
# When the feature is disabled in the configured build, the image is not built.
if grep -q '^NAIM_FEATURE_DELEGATION:BOOL=OFF' "${build_dir}/CMakeCache.txt" 2>/dev/null; then
  echo "NAIM_FEATURE_DELEGATION is disabled in ${build_dir}; skipping connector-server image."
  exit 0
fi

artifact_root="build/${runtime_target_os}/${runtime_target_arch}"
image_work_root="${NAIM_RUNTIME_IMAGE_CONTEXT_ROOT:-${build_dir}/image-contexts}"

# Find CMake executable
if [[ -x "${script_dir}/find-cmake.sh" ]]; then
  cmake_exe="$("${script_dir}/find-cmake.sh")"
else
  cmake_exe="cmake"
fi

echo "Building C++ target naim-server-connector..."
"${cmake_exe}" --build "${build_dir}" --target naim-server-connector

# Build C++ target for connector-server
echo "Building C++ target naim-server-connector..."
"${cmake_exe}" --build "${build_dir}" --target naim-server-connector

# Prepare isolated temporary context for Docker
mkdir -p "${image_work_root}"
image_context="$(mktemp -d "${image_work_root}/connector-image-context.XXXXXX")"
cleanup_image_context() {
  rm -rf "${image_context}" 2>/dev/null || sudo -n rm -rf "${image_context}" 2>/dev/null || true
}
trap cleanup_image_context EXIT

# Create artifact target directories
mkdir -p "${image_context}/${artifact_root}"
cp -R "${repo_root}/runtime" "${image_context}/runtime"

# Overlay generated Dockerfiles from CMake if available
overlay_generated_runtime_dockerfiles() {
  local generated_runtime_dir="${build_dir}/generated/runtime"
  local generated_file=""
  local relative_path=""
  local target_path=""

  if [[ ! -d "${generated_runtime_dir}" ]]; then
    return 0
  fi

  while IFS= read -r generated_file; do
    relative_path="${generated_file#${generated_runtime_dir}/}"
    target_path="${image_context}/runtime/${relative_path}"
    mkdir -p "$(dirname -- "${target_path}")"
    cp "${generated_file}" "${target_path}"
  done < <(find "${generated_runtime_dir}" -type f -name Dockerfile | sort)
}
overlay_generated_runtime_dockerfiles

# Copy target binary into build context
binary_name="naim-server-connector"
if [[ -f "${build_dir}/${binary_name}" ]]; then
  cp "${build_dir}/${binary_name}" "${image_context}/${artifact_root}/${binary_name}"
else
  echo "error: Binary ${build_dir}/${binary_name} not found!" >&2
  exit 1
fi

# Check Dockerfile existence (supports CMake processed Dockerfile or source Dockerfile.in/Dockerfile)
dockerfile_path="${image_context}/runtime/connector-server/Dockerfile"
if [[ ! -f "${dockerfile_path}" && -f "${image_context}/runtime/connector-server/Dockerfile.in" ]]; then
  dockerfile_path="${image_context}/runtime/connector-server/Dockerfile.in"
fi

if [[ ! -f "${dockerfile_path}" ]]; then
  echo "error: Dockerfile for connector-server not found in runtime/connector-server/" >&2
  exit 1
fi

# Prepare build arguments
artifact_build_args=(
  --build-arg "NAIM_ARTIFACT_OS=${runtime_target_os}"
  --build-arg "NAIM_ARTIFACT_ARCH=${runtime_target_arch}"
  --build-arg "BASE_IMAGE=${base_tag}"
)

# Execute Docker build for connector-server
echo "Building Docker image ${connector_tag}..."
"${docker_cmd[@]}" build \
  -f "${dockerfile_path}" \
  "${artifact_build_args[@]}" \
  -t "${connector_tag}" \
  "${image_context}"

echo "Connector server image is ready: ${connector_tag}"
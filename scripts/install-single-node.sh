#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage:
  install-single-node.sh [--build-type Debug|Release] [--listen-port <port>] [--node <name>] [--with-web-ui] [--no-cuda] [--skip-prereqs] [--skip-image-build]

Builds naim-node on the current Linux host, installs controller+local-hostd as systemd services,
and starts them. With --with-web-ui it also starts the Web UI from
runtime/web-ui/docker-compose.yml. It pulls the image registry.example.org/naim/web-ui:latest-root before
the build. The registry needs a "sudo docker login registry.example.org". Without it the installer uses a
local copy of this image. To use another image, set NAIM_WEB_UI_IMAGE, for example to the image
naim/web-ui:dev of an older installation. Its base path must be "/".

By default the installer builds CUDA runtime artifacts for the local GPU architecture only.
Set NAIM_CUDA_NATIVE=OFF and NAIM_CUDA_ARCHITECTURES=<list> before running the installer if you
need portable runtime images for multiple GPU generations.
NAIM_MCP_ALLOWED_HOSTS and NAIM_MCP_ALLOWED_ORIGINS of the installer go into the environment of
the controller service. They are the hosts and the web origins that the MCP endpoint /mcp accepts
in addition to this computer, with a comma between them.
Pass --no-cuda to build CPU-only runtime binaries and skip CUDA toolkit checks.
EOF
}

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "${script_dir}/.." && pwd)"
source "${script_dir}/build-context.sh"

build_type="Debug"
listen_port="18080"
node_name="local-hostd"
with_web_ui="no"
skip_prereqs="no"
skip_image_build="no"
enable_cuda="$(naim_normalize_on_off_auto "${NAIM_ENABLE_CUDA:-auto}")"
backend_auto_detect="${NAIM_BACKEND_AUTO_DETECT:-}"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --build-type)
      build_type="${2:-}"
      shift 2
      ;;
    --listen-port)
      listen_port="${2:-}"
      shift 2
      ;;
    --node)
      node_name="${2:-}"
      shift 2
      ;;
    --with-web-ui)
      with_web_ui="yes"
      shift
      ;;
    --no-cuda|--cpu)
      enable_cuda="OFF"
      shift
      ;;
    --with-cuda|--cuda)
      enable_cuda="ON"
      shift
      ;;
    --skip-prereqs)
      skip_prereqs="yes"
      shift
      ;;
    --skip-image-build)
      skip_image_build="yes"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "error: unknown argument '$1'" >&2
      usage >&2
      exit 1
      ;;
  esac
done

if [[ "$(uname -s)" != "Linux" ]]; then
  echo "error: install-single-node.sh currently supports Linux hosts only" >&2
  exit 1
fi

run_as_root() {
  if [[ "$(id -u)" == "0" ]]; then
    "$@"
    return
  fi
  if ! command -v sudo >/dev/null 2>&1; then
    echo "error: sudo is required for installation steps" >&2
    exit 1
  fi
  sudo "$@"
}

run_as_invoking_user() {
  if [[ "$(id -u)" == "0" ]] && [[ -n "${SUDO_USER:-}" ]] && [[ "${SUDO_USER}" != "root" ]]; then
    local user_home
    user_home="$(getent passwd "${SUDO_USER}" | cut -d: -f6)"
    sudo -u "${SUDO_USER}" env \
      PATH="${PATH}" \
      HOME="${user_home}" \
      DOCKER_CONTEXT="${DOCKER_CONTEXT:-}" \
      DOCKER_HOST="${DOCKER_HOST:-}" \
      VCPKG_ROOT="${VCPKG_ROOT:-}" \
      XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-}" \
      NAIM_BUILD_JOBS="${NAIM_BUILD_JOBS:-}" \
      NAIM_ENABLE_CUDA="${NAIM_ENABLE_CUDA:-}" \
      NAIM_BACKEND_AUTO_DETECT="${NAIM_BACKEND_AUTO_DETECT:-}" \
      NAIM_CUDA_NATIVE="${NAIM_CUDA_NATIVE:-}" \
      NAIM_CUDA_ARCHITECTURES="${NAIM_CUDA_ARCHITECTURES:-}" \
      NAIM_CUDA_NVCC_JOBS="${NAIM_CUDA_NVCC_JOBS:-}" \
      NAIM_RUNTIME_BUILD_TYPE="${NAIM_RUNTIME_BUILD_TYPE:-}" \
      "$@"
    return
  fi
  "$@"
}

install_gpu_apparmor_profile() {
  "${script_dir}/security/install-gpu-apparmor-profile.sh"
}

docker_cli_available() {
  if command -v docker >/dev/null 2>&1; then
    return 0
  fi

  local windows_docker="/mnt/c/Program Files/Docker/Docker/resources/bin/docker.exe"
  [[ -x "${windows_docker}" ]]
}

wait_for_http() {
  local url="$1"
  local attempts="${2:-30}"
  for _ in $(seq 1 "${attempts}"); do
    if curl -fsS "${url}" >/dev/null 2>&1; then
      return 0
    fi
    sleep 1
  done
  return 1
}

stop_existing_naim_processes() {
  echo "[install-single-node] stopping existing naim services and stray processes"
  run_as_root systemctl stop naim-node-controller.service naim-node-hostd.service >/dev/null 2>&1 || true

  local patterns=(
    "/naim-node run controller"
    "/naim-controller serve"
    "/naim-node run hostd"
  )
  local pattern
  for pattern in "${patterns[@]}"; do
    run_as_root pkill -f "${pattern}" >/dev/null 2>&1 || true
  done
}

prepare_runtime_storage_root() {
  local runtime_link="/var/lib/naim-node/runtime"
  local runtime_target="${storage_root%/}/runtime"

  echo "[install-single-node] preparing runtime storage at ${runtime_target}"
  run_as_root mkdir -p "/var/lib/naim-node"
  run_as_root mkdir -p "${storage_root}"
  run_as_root mkdir -p "${runtime_target}"

  if [[ -L "${runtime_link}" ]]; then
    local current_target=""
    current_target="$(run_as_root readlink "${runtime_link}")"
    if [[ "${current_target}" == "${runtime_target}" ]]; then
      return
    fi
    run_as_root rm -f "${runtime_link}"
  elif [[ -d "${runtime_link}" ]]; then
    if run_as_root find "${runtime_link}" -mindepth 1 -print -quit | grep -q .; then
      run_as_root cp -a "${runtime_link}/." "${runtime_target}/"
    fi
    run_as_root rm -rf "${runtime_link}"
  elif [[ -e "${runtime_link}" ]]; then
    run_as_root rm -f "${runtime_link}"
  fi

  run_as_root ln -s "${runtime_target}" "${runtime_link}"
}

install_prereqs_if_needed() {
  if [[ "${skip_prereqs}" == "yes" ]]; then
    return
  fi
  if ! command -v apt-get >/dev/null 2>&1; then
    echo "[install-single-node] skipping apt prerequisites: apt-get not found"
    return
  fi

  local packages=(
    ca-certificates
    curl
    cmake
    git
    jq
    libssl-dev
    libcurl4-openssl-dev
    ninja-build
    patchelf
    pkg-config
    python3
    python3-venv
    rsync
    sqlite3
  )

  echo "[install-single-node] installing apt prerequisites"
  run_as_root apt-get update
  run_as_root apt-get install -y "${packages[@]}"
  if docker_cli_available; then
    echo "[install-single-node] Docker CLI already exists; skipping apt Docker package installation"
  else
    local docker_packages=(
      docker.io
      docker-compose-plugin
    )
    run_as_root apt-get install -y "${docker_packages[@]}" || run_as_root apt-get install -y docker.io || true
  fi
  run_as_root apt-get clean || true
}

install_hugging_face_client_if_needed() {
  local client_root="/opt/naim/huggingface"
  local client_path="${client_root}/bin/hf"
  if run_as_root test -x "${client_path}"; then
    echo "[install-single-node] Hugging Face Xet client already exists"
    return
  fi
  if [[ "${skip_prereqs}" == "yes" ]]; then
    echo "[install-single-node] Hugging Face Xet client is not installed; Hugging Face downloads will use the HTTP fallback"
    return
  fi
  if ! command -v python3 >/dev/null 2>&1; then
    echo "error: python3 is required to install the Hugging Face Xet client" >&2
    exit 1
  fi

  echo "[install-single-node] installing Hugging Face Xet client"
  run_as_root mkdir -p "$(dirname -- "${client_root}")"
  run_as_root python3 -m venv "${client_root}"
  run_as_root "${client_root}/bin/python" -m pip install --upgrade pip
  run_as_root "${client_root}/bin/python" -m pip install \
    "huggingface_hub[hf-xet]==1.26.0"
}

apt_package_has_candidate() {
  local package_name="$1"
  local policy_output
  policy_output="$(apt-cache policy "${package_name}" 2>/dev/null || true)"
  [[ -n "${policy_output}" ]] && ! grep -Fq 'Candidate: (none)' <<<"${policy_output}"
}

have_nvcc() {
  if command -v nvcc >/dev/null 2>&1; then
    return 0
  fi
  local candidate=""
  for candidate in \
    /usr/local/cuda/bin/nvcc \
    /usr/local/cuda-13.1/bin/nvcc \
    /usr/local/cuda-13.0/bin/nvcc \
    /usr/lib/nvidia-cuda-toolkit/bin/nvcc; do
    if [[ -x "${candidate}" ]]; then
      return 0
    fi
  done
  return 1
}

install_cuda_toolkit_if_needed() {
  if ! command -v nvidia-smi >/dev/null 2>&1; then
    return
  fi
  if have_nvcc; then
    return
  fi
  if [[ "${skip_prereqs}" == "yes" ]]; then
    echo "[install-single-node] skipping CUDA toolkit install because --skip-prereqs was requested"
    return
  fi
  if ! command -v apt-get >/dev/null 2>&1; then
    echo "[install-single-node] skipping CUDA toolkit install: apt-get not found"
    return
  fi

  local package_name=""
  local candidates=(
    cuda-toolkit-13-1
    cuda-toolkit-13-0
    nvidia-cuda-toolkit
  )
  local candidate
  for candidate in "${candidates[@]}"; do
    if apt_package_has_candidate "${candidate}"; then
      package_name="${candidate}"
      break
    fi
  done

  if [[ -z "${package_name}" ]]; then
    echo "[install-single-node] CUDA toolkit package was not found in apt sources"
    return
  fi

  echo "[install-single-node] installing CUDA toolkit package ${package_name}"
  run_as_root apt-get install -y "${package_name}"
  run_as_root apt-get clean || true
}

config_summary="$("${repo_root}/scripts/naim-devtool.sh" config-summary --config "${repo_root}/config/naim-node-config.json")"
storage_root="$(printf '%s\n' "${config_summary}" | sed -n '1p')"
model_cache_root="$(printf '%s\n' "${config_summary}" | sed -n '2p')"

install_prereqs_if_needed
install_hugging_face_client_if_needed
if [[ "${enable_cuda}" == "AUTO" ]]; then
  if [[ -z "${backend_auto_detect}" ]]; then
    backend_auto_detect="ON"
  fi
  if naim_host_has_nvidia_gpu; then
    enable_cuda="ON"
  else
    enable_cuda="OFF"
  fi
elif [[ -z "${backend_auto_detect}" ]]; then
  backend_auto_detect="OFF"
fi

export NAIM_ENABLE_CUDA="${enable_cuda}"
export NAIM_BACKEND_AUTO_DETECT="$(naim_normalize_on_off "${backend_auto_detect}")"

if [[ "${NAIM_ENABLE_CUDA}" == "ON" ]]; then
  install_cuda_toolkit_if_needed
  install_gpu_apparmor_profile
else
  echo "[install-single-node] skipping CUDA toolkit install because --no-cuda was requested"
fi

if [[ "${NAIM_ENABLE_CUDA}" == "ON" ]]; then
  detected_cuda_architectures=""
  if detected_cuda_architectures="$(naim_detect_cuda_architectures)"; then
    if [[ -z "${NAIM_CUDA_NATIVE:-}" && -z "${NAIM_CUDA_ARCHITECTURES:-}" ]]; then
      export NAIM_CUDA_ARCHITECTURES="${detected_cuda_architectures}"
    elif [[ "${detected_cuda_architectures}" == "121a-real" && "${NAIM_CUDA_ARCHITECTURES:-}" == "120a-real" ]]; then
      export NAIM_CUDA_ARCHITECTURES="${detected_cuda_architectures}"
    fi
  elif [[ -z "${NAIM_CUDA_NATIVE:-}" && -z "${NAIM_CUDA_ARCHITECTURES:-}" ]]; then
    export NAIM_CUDA_NATIVE=ON
  fi
fi

if [[ "${NAIM_ENABLE_CUDA}" == "ON" && "${NAIM_CUDA_ARCHITECTURES:-}" == "121a-real" && -z "${NAIM_CUDA_NVCC_JOBS:-}" ]]; then
  export NAIM_CUDA_NVCC_JOBS=4
fi

if [[ "${with_web_ui}" == "yes" ]]; then
  # Before the long build: an image that is not available must not stop a complete installation.
  web_ui_image="${NAIM_WEB_UI_IMAGE:-registry.example.org/naim/web-ui:latest-root}"
  if [[ -n "${NAIM_WEB_UI_IMAGE:-}" ]] && run_as_root docker image inspect "${web_ui_image}" >/dev/null 2>&1; then
    echo "[install-single-node] using the local image ${web_ui_image}"
  elif ! run_as_root docker pull "${web_ui_image}"; then
    if ! run_as_root docker image inspect "${web_ui_image}" >/dev/null 2>&1; then
      echo "error: cannot get ${web_ui_image}. If the registry needs a login, run 'sudo docker login <registry>'. Or set NAIM_WEB_UI_IMAGE to a local image with the base path /" >&2
      exit 1
    fi
    echo "warning: the registry did not give the image; the local ${web_ui_image} is used" >&2
  fi
fi

echo "[install-single-node] building host binaries (${build_type})"
run_as_invoking_user "${script_dir}/build-host.sh" "${build_type}"

if [[ "${skip_image_build}" != "yes" ]]; then
  echo "[install-single-node] building runtime images"
  export NAIM_RUNTIME_BUILD_TYPE="${build_type}"
  run_as_invoking_user "${script_dir}/build-runtime-images.sh"
fi

build_dir="$("${script_dir}/print-build-dir.sh")"
launcher_binary="${build_dir}/naim-node"

if [[ ! -x "${launcher_binary}" ]]; then
  echo "error: launcher binary not found: ${launcher_binary}" >&2
  exit 1
fi

stop_existing_naim_processes
prepare_runtime_storage_root

install_args=(
  install
  controller
  --with-hostd
  --listen-port "${listen_port}"
  --node "${node_name}"
  --storage-root "${storage_root}"
  --mcp-allowed-hosts "${NAIM_MCP_ALLOWED_HOSTS:-}"
  --mcp-allowed-origins "${NAIM_MCP_ALLOWED_ORIGINS:-}"
)

run_as_root /usr/bin/python3 -I "${script_dir}/install-runtime-security.py"

echo "[install-single-node] installing controller and local hostd services"
install_output="$(run_as_root "${launcher_binary}" "${install_args[@]}" | tee >(cat >&2))"

echo "[install-single-node] verifying services"
run_as_root systemctl is-active --quiet naim-node-controller.service
run_as_root systemctl is-active --quiet naim-node-hostd.service
if ! wait_for_http "http://127.0.0.1:${listen_port}/health" 30; then
  echo "error: controller health endpoint did not become ready on port ${listen_port}" >&2
  exit 1
fi

if [[ "${with_web_ui}" == "yes" ]]; then
  echo "[install-single-node] starting the Web UI"
  # In a container, 127.0.0.1 is the container and not this host.
  controller_upstream="$(sed -n 's/^controller_internal_url=//p' <<<"${install_output}")"
  web_ui_compose=(
    run_as_root env
    NAIM_WEB_UI_IMAGE="${web_ui_image}"
    NAIM_CONTROLLER_UPSTREAM="${controller_upstream/127.0.0.1/host.docker.internal}"
    NAIM_WEB_UI_LISTEN=18081
    docker compose -f "${repo_root}/runtime/web-ui/docker-compose.yml"
  )
  # Containers of an older version have the same name but another project. It also
  # had the container naim-mcp: now the controller serves MCP.
  run_as_root docker rm -f naim-web-ui naim-mcp >/dev/null 2>&1 || true
  "${web_ui_compose[@]}" up -d --pull never
  if ! wait_for_http "http://127.0.0.1:18081/api/v1/health" 30; then
    echo "error: the Web UI did not reach the controller through port 18081" >&2
    exit 1
  fi
fi

echo "installed=ok"
echo "controller_api_url=http://127.0.0.1:${listen_port}"
if [[ "${with_web_ui}" == "yes" ]]; then
  echo "web_ui_url=http://127.0.0.1:18081"
fi
echo "node=${node_name}"
echo "storage_root=${storage_root}"
if [[ -n "${model_cache_root}" ]]; then
  echo "model_cache_root=${model_cache_root}"
fi
echo "next_step=${repo_root}/scripts/run-plane.sh v2-llama-backend"

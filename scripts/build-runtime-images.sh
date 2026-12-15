#!/usr/bin/env bash
set -euo pipefail

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
repo_root="$(cd -- "${script_dir}/.." && pwd)"
source "${script_dir}/build-context.sh"

skip_web_ui="no"
skip_training="no"
skip_vllm="no"
inference_only="no"
full_release="no"
dependencies_only="no"
while [[ "${1:-}" == --* ]]; do
  case "${1:-}" in
    --full-release)
      full_release="yes"
      shift
      ;;
    --inference-only)
      inference_only="yes"
      shift
      ;;
    --skip-web-ui)
      skip_web_ui="yes"
      shift
      ;;
    --skip-training)
      skip_training="yes"
      shift
      ;;
    --skip-vllm)
      skip_vllm="yes"
      shift
      ;;
    --dependencies-only)
      # Builds the base, GPU base, and Python dependency images only.
      dependencies_only="yes"
      shift
      ;;
    *)
      echo "error: unknown option: ${1}" >&2
      exit 1
      ;;
  esac
done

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
  cat >&2 <<'EOF'

For WSL + Docker Desktop, make sure Docker Desktop is running and WSL integration
is enabled for this distribution. Then verify that this exact command works:

  docker version
EOF
  return 1
}

read -r detected_target_os detected_target_arch < <(naim_detect_host_target "${script_dir}")
runtime_target_os="${NAIM_RUNTIME_TARGET_OS:-${detected_target_os}}"
runtime_target_arch="${NAIM_RUNTIME_TARGET_ARCH:-${detected_target_arch}}"
runtime_build_type="${NAIM_RUNTIME_BUILD_TYPE:-${NAIM_BUILD_TYPE:-Debug}}"

if [[ "${runtime_target_os}" != "linux" ]]; then
  cat >&2 <<EOF
error: runtime images require Linux binaries, but the detected build target is ${runtime_target_os}/${runtime_target_arch}

Run this script on a Linux host, or set NAIM_RUNTIME_TARGET_OS=linux and
NAIM_RUNTIME_TARGET_ARCH=<x64|arm64> on a Linux builder that can build that target.
EOF
  exit 1
fi

resolve_docker

build_runtime_image() {
  "${docker_cmd[@]}" build "$@" || return "$?"
  if [[ -n "${NAIM_LOCAL_BUILD_CACHE_MAX_USED_SPACE:-}" ]]; then
    # Large contexts can fill the builder between release components. Keep the
    # configured bound after each completed image, while retaining its tag.
    bash "${script_dir}/ci/prune-builder-cache.sh" \
      "${NAIM_LOCAL_BUILD_CACHE_MAX_USED_SPACE}" \
      "${NAIM_LOCAL_BUILD_CACHE_RESERVED_SPACE:-}" "${docker_cmd[@]}"
  fi
}

# CUDA fetches vLLM from the default pip index; every other backend requires a
# backend-specific wheel (NAIM_VLLM_BACKEND_WHEEL) in the local wheelhouse.
vllm_chain_available() {
  if [[ "${runtime_backend}" == cuda ]]; then
    return 0
  fi
  [[ -n "${NAIM_VLLM_BACKEND_WHEEL:-}" ]]
}

base_tag="${1:-naim/base-runtime:dev}"
infer_tag="${2:-naim/infer-runtime:dev}"
worker_tag="${3:-naim/worker-runtime:dev}"
web_ui_tag="${4:-naim/web-ui:dev}"
skills_tag="${5:-naim/skills-runtime:dev}"
webgateway_tag="${6:-naim/webgateway-runtime:dev}"
interaction_tag="${7:-naim/interaction-runtime:dev}"
controller_tag="${8:-naim/controller:dev}"
hostd_tag="${9:-naim/hostd:dev}"
knowledge_tag="${10:-naim/knowledge-runtime:dev}"
voice_module_tag="${11:-naim/voice-module:dev}"
voice_maker_tag="${12:-naim/voice-maker:dev}"
maglev_service_tag="${13:-naim/maglev-service:dev}"
vllm_tag="${14:-naim/vllm-runtime:dev}"
vllm_deps_tag="${15:-naim/vllm-python-deps:dev}"
voice_maker_deps_tag="${16:-naim/voice-maker-python-deps:dev}"
training_tag="${17:-naim/training-runtime:dev}"
training_deps_tag="${18:-naim/training-python-deps:dev}"
gpu_base_tag="${19:-naim/gpu-base-runtime:dev}"
mcp_tag="${20:-naim/mcp:dev}"
outbound_broker_tag="${21:-naim/outbound-broker:dev}"
skill_runner_tag="${22:-naim/skill-runner:dev}"

if [[ "${inference_only}" == yes ]]; then
  export NAIM_ENABLE_CEF_BROWSING=OFF
  export NAIM_CMAKE_ARGS="${NAIM_CMAKE_ARGS:-} -DNAIM_ENABLE_VOICE_MODULE=OFF"
  "${script_dir}/configure-build.sh" "${runtime_target_os}" "${runtime_target_arch}" "${runtime_build_type}"
else
  "${script_dir}/build-target.sh" "${runtime_target_os}" "${runtime_target_arch}" "${runtime_build_type}"
fi

build_dir="$("${script_dir}/print-build-dir.sh" "${runtime_target_os}" "${runtime_target_arch}")"
artifact_root="build/${runtime_target_os}/${runtime_target_arch}"
turboquant_artifact_root="build-turboquant/${runtime_target_os}/${runtime_target_arch}"
turboquant_build_dir="${NAIM_TURBOQUANT_BUILD_DIR:-${repo_root}/${turboquant_artifact_root}}"
image_work_root="${NAIM_RUNTIME_IMAGE_CONTEXT_ROOT:-${build_dir}/image-contexts}"
cmake_exe="$("${script_dir}/find-cmake.sh")"

runtime_backend="$(cat "${build_dir}/naim-runtime-backend.txt")"
# Every backend builds the full image set; Vulkan resolves PyTorch components
# to CPU dependencies inside the Dockerfiles. TurboQuant is a CUDA-only
# llama.cpp variant and is not part of the Vulkan image set.
if [[ "${runtime_backend}" == vulkan && "${NAIM_REQUIRE_TURBOQUANT:-0}" == "1" ]]; then
  echo "error: the Vulkan image set does not include TurboQuant (CUDA-only variant)" >&2
  echo "info: run scripts/build-turboquant-runtime.sh first or unset NAIM_REQUIRE_TURBOQUANT" >&2
  exit 1
fi
if [[ "${full_release}" == yes && "${inference_only}" == yes ]]; then
  echo "error: a full release cannot publish an inference-only image set (backend=${runtime_backend})" >&2
  exit 1
fi
if [[ "${inference_only}" == yes ]]; then
  "${cmake_exe}" --build "${build_dir}" --parallel "${NAIM_BUILD_JOBS:-4}" \
    --target naim-controller naim-hostd naim-node naim-inferctl naim-plane-link naim-workerd llama-server llama-fit-params
else
  "${cmake_exe}" --build "${build_dir}" --target all
fi

mkdir -p "${image_work_root}"
image_context="$(mktemp -d "${image_work_root}/runtime-image-context.XXXXXX")"
cleanup_image_context() {
  rm -rf "${image_context}" 2>/dev/null || sudo -n rm -rf "${image_context}" 2>/dev/null || true
}
trap cleanup_image_context EXIT

mkdir -p "${image_context}/${artifact_root}/bin"
mkdir -p "${image_context}/${turboquant_artifact_root}/bin"
cp -R "${repo_root}/runtime" "${image_context}/runtime"
mkdir -p "${image_context}/scripts"
cp "${repo_root}/scripts/naim-runtime-network.py" "${image_context}/scripts/"
cp "${repo_root}/scripts/naim-skill-runner-cgroup.py" "${image_context}/scripts/"
cp "${repo_root}/scripts/configure-outbound-issuer.py" "${image_context}/scripts/"
mkdir -p "${image_context}/scripts/security"
cp "${repo_root}/scripts/security/naim-skill-runner.seccomp.json" "${image_context}/scripts/security/"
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
binaries=(naim-controller naim-hostd naim-node naim-inferctl naim-plane-link naim-workerd)
if [[ "${inference_only}" != yes ]]; then
  binaries+=(naim-skillsd naim-officed naim-knowledged naim-webgatewayd naim-interactiond naim-voice-moduled)
fi
unicode_binaries=()
for binary in "${binaries[@]}"; do
  bash "${script_dir}/stage-native-executable.sh" "${build_dir}/${binary}" "${image_context}/${artifact_root}/${binary}"
  unicode_binaries+=("${build_dir}/${binary}")
done
bash "${script_dir}/stage-unicode-runtime.sh" \
  "${image_context}/${artifact_root}/runtime-libs" "${unicode_binaries[@]}"
if [[ "${inference_only}" != yes ]]; then
  "${script_dir}/stage-cef-runtime.sh" "${build_dir}" "${image_context}/${artifact_root}"
fi
bash "${script_dir}/stage-runtime-artifact.sh" "${build_dir}/bin/llama-server" \
  "${image_context}/${artifact_root}/bin/llama-server"
bash "${script_dir}/stage-runtime-artifact.sh" "${build_dir}/bin/llama-fit-params" \
  "${image_context}/${artifact_root}/bin/llama-fit-params"
copy_turboquant_binary() {
  local binary="$1"
  local source_path="${turboquant_build_dir}/bin/${binary}"
  local target_path="${image_context}/${turboquant_artifact_root}/bin/${binary}"

  if [[ "${runtime_backend}" != vulkan && -x "${source_path}" ]]; then
    bash "${script_dir}/stage-runtime-artifact.sh" "${source_path}" "${target_path}"
    return
  fi

  if [[ "${NAIM_REQUIRE_TURBOQUANT:-0}" == "1" ]]; then
    echo "error: required TurboQuant binary was not found: ${source_path}" >&2
    echo "run scripts/build-turboquant-runtime.sh first, or unset NAIM_REQUIRE_TURBOQUANT for local images" >&2
    exit 1
  fi

  echo "info: llama.cpp TurboQuant binary not found; adding unsupported-runtime placeholder for ${binary}" >&2
  echo "info: vLLM TurboQuant uses runtime kv_cache_dtype and does not require this binary" >&2
  cat > "${target_path}" <<EOF
#!/usr/bin/env sh
echo "TurboQuant runtime is not included in this local image. Run scripts/build-turboquant-runtime.sh and rebuild images, or use the default runtime flavor." >&2
exit 127
EOF
  chmod +x "${target_path}"
}

copy_turboquant_binary llama-server

prepare_vllm_wheelhouse_context() {
  local source_dir="${NAIM_VLLM_WHEELHOUSE:-}"
  local target_dir="${image_context}/runtime/vllm/wheelhouse"

  rm -rf "${target_dir}"
  mkdir -p "${target_dir}"

  if [[ -z "${source_dir}" ]]; then
    return 0
  fi
  if [[ ! -d "${source_dir}" ]]; then
    echo "warning: vLLM wheelhouse directory does not exist, falling back to pip index: ${source_dir}" >&2
    return 0
  fi
  if ! find "${source_dir}" -maxdepth 1 -name '*.whl' -print -quit | grep -q .; then
    echo "warning: vLLM wheelhouse has no wheels, falling back to pip index: ${source_dir}" >&2
    return 0
  fi

  if cp -al "${source_dir}/." "${target_dir}/" 2>/dev/null; then
    :
  else
    cp -a "${source_dir}/." "${target_dir}/"
  fi
  echo "vLLM wheelhouse context=${target_dir}"
}

voice_maker_wheelhouse_context_ready="no"
prepare_voice_maker_wheelhouse_context() {
  local source_dir="${NAIM_VOICE_MAKER_WHEELHOUSE:-}"
  local target_dir="${image_context}/runtime/voice-maker-deps/wheelhouse"

  voice_maker_wheelhouse_context_ready="no"
  rm -rf "${target_dir}"
  mkdir -p "${target_dir}"

  if [[ -n "${source_dir}" ]]; then
    if [[ ! -d "${source_dir}" ]]; then
      echo "warning: Voice Maker wheelhouse directory does not exist, falling back to pip index: ${source_dir}" >&2
    elif ! find "${source_dir}" -maxdepth 1 -name '*.whl' -print -quit | grep -q .; then
      echo "warning: Voice Maker wheelhouse has no wheels, falling back to pip index: ${source_dir}" >&2
    else
      if cp -al "${source_dir}/." "${target_dir}/" 2>/dev/null; then
        :
      else
        cp -a "${source_dir}/." "${target_dir}/"
      fi
      voice_maker_wheelhouse_context_ready="yes"
      echo "Voice Maker wheelhouse context=${target_dir}"
    fi
  fi

  # A backend vLLM wheel (NAIM_VLLM_BACKEND_WHEEL) lives in the vLLM wheelhouse;
  # merge it in so the Voice Maker image can bundle vLLM the same way the vLLM
  # dependency image does.
  if [[ -n "${NAIM_VLLM_BACKEND_WHEEL:-}" && "${NAIM_VLLM_BACKEND_WHEEL}" != */* \
        && -n "${NAIM_VLLM_PIP_FIND_LINKS:-}" \
        && -f "${NAIM_VLLM_PIP_FIND_LINKS}/${NAIM_VLLM_BACKEND_WHEEL}" ]]; then
    cp -a "${NAIM_VLLM_PIP_FIND_LINKS}/${NAIM_VLLM_BACKEND_WHEEL}" "${target_dir}/"
    voice_maker_wheelhouse_context_ready="yes"
    echo "Voice Maker wheelhouse merged vLLM wheel ${NAIM_VLLM_BACKEND_WHEEL} into ${target_dir}"
  fi
}

training_wheelhouse_context_ready="no"
prepare_training_wheelhouse_context() {
  local source_dir="${NAIM_TRAINING_WHEELHOUSE:-}"
  local target_dir="${image_context}/runtime/training-deps/wheelhouse"

  training_wheelhouse_context_ready="no"
  rm -rf "${target_dir}"
  mkdir -p "${target_dir}"

  if [[ -z "${source_dir}" ]]; then
    return 0
  fi
  if [[ ! -d "${source_dir}" ]]; then
    echo "warning: Training wheelhouse directory does not exist, falling back to pip index: ${source_dir}" >&2
    return 0
  fi
  if ! find "${source_dir}" -maxdepth 1 -name '*.whl' -print -quit | grep -q .; then
    echo "warning: Training wheelhouse has no wheels, falling back to pip index: ${source_dir}" >&2
    return 0
  fi

  if cp -al "${source_dir}/." "${target_dir}/" 2>/dev/null; then
    :
  else
    cp -a "${source_dir}/." "${target_dir}/"
  fi
  training_wheelhouse_context_ready="yes"
  echo "Training wheelhouse context=${target_dir}"
}

image_ref_looks_remote() {
  local ref="$1"
  local registry="${ref%%/*}"

  [[ "${ref}" == */*:* ]] && [[ "${registry}" == *.* || "${registry}" == *:* || "${registry}" == "localhost" ]]
}

manifest_dependency_image_ref() {
  local image_name="$1"
  local manifest_path="${NAIM_DEPENDENCY_IMAGES_MANIFEST:-}"

  if [[ -z "${manifest_path}" || ! -f "${manifest_path}" ]]; then
    return 1
  fi

  python3 - "${manifest_path}" "${image_name}" <<'PY'
import json
import sys

manifest_path, image_name = sys.argv[1:3]
with open(manifest_path, "r", encoding="utf-8") as handle:
    manifest = json.load(handle)
ref = manifest.get("images", {}).get(image_name, "")
if not ref:
    raise SystemExit(1)
print(ref)
PY
}

try_use_dependency_source_image() {
  local target_ref="$1"
  local source_ref="$2"
  local label="$3"

  if [[ -z "${source_ref}" || "${source_ref}" == "${target_ref}" ]]; then
    return 1
  fi

  if ! "${docker_cmd[@]}" image inspect "${source_ref}" >/dev/null 2>&1; then
    if ! image_ref_looks_remote "${source_ref}"; then
      return 1
    fi
    echo "pulling ${label} dependency source image ${source_ref}"
    if ! "${docker_cmd[@]}" pull "${source_ref}"; then
      return 1
    fi
  fi

  echo "using ${label} dependency source image ${source_ref} as ${target_ref}"
  "${docker_cmd[@]}" tag "${source_ref}" "${target_ref}"
}

try_pull_existing_vllm_deps_image() {
  local ref="$1"
  local source_ref=""

  if [[ "${NAIM_VLLM_DEPS_REFRESH:-0}" =~ ^(1|true|TRUE|yes|YES|on|ON)$ ]]; then
    return 1
  fi
  if "${docker_cmd[@]}" image inspect "${ref}" >/dev/null 2>&1; then
    echo "using local vLLM dependency image ${ref}"
    return 0
  fi
  source_ref="${NAIM_VLLM_DEPS_SOURCE_IMAGE:-}"
  if [[ -z "${source_ref}" ]]; then
    source_ref="$(manifest_dependency_image_ref "vllm-python-deps" || true)"
  fi
  if try_use_dependency_source_image "${ref}" "${source_ref}" "vLLM"; then
    return 0
  fi
  if ! image_ref_looks_remote "${ref}"; then
    return 1
  fi
  if ! "${docker_cmd[@]}" manifest inspect "${ref}" >/dev/null 2>&1; then
    return 1
  fi

  echo "using existing vLLM dependency image ${ref}"
  "${docker_cmd[@]}" pull "${ref}"
}

build_vllm_deps_image() {
  local -a vllm_deps_build_args=()

  if [ ! -f "${image_context}/runtime/vllm-deps/Dockerfile" ]; then
    return 1
  fi

  if try_pull_existing_vllm_deps_image "${vllm_deps_tag}"; then
    return 0
  fi
  prepare_vllm_wheelhouse_context
  vllm_deps_build_args+=(--build-arg "GPU_BASE_IMAGE=${gpu_base_tag}")
  vllm_deps_build_args+=(--build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}")
  # The CUDA vLLM base image depends on the architecture. Pass it: the
  # BuildKit of Docker 26 does not set TARGETARCH for FROM.
  if [[ "${runtime_target_arch}" == arm64 ]]; then
    vllm_deps_build_args+=(--build-arg "NAIM_VLLM_ARCH=arm64")
  else
    vllm_deps_build_args+=(--build-arg "NAIM_VLLM_ARCH=amd64")
  fi

  if [[ -n "${NAIM_VLLM_PIP_PACKAGES:-}" ]]; then
    vllm_deps_build_args+=(--build-arg "VLLM_PIP_PACKAGES=${NAIM_VLLM_PIP_PACKAGES}")
  fi
  if [[ -n "${NAIM_VLLM_WHEELHOUSE:-}" && -d "${NAIM_VLLM_WHEELHOUSE}" ]]; then
    vllm_deps_build_args+=(--build-arg "VLLM_PIP_FIND_LINKS=/runtime/vllm/wheelhouse")
  fi
  if [[ -n "${NAIM_VLLM_PIP_EXTRA_ARGS:-}" ]]; then
    vllm_deps_build_args+=(--build-arg "VLLM_PIP_EXTRA_ARGS=${NAIM_VLLM_PIP_EXTRA_ARGS}")
  fi
  if [[ -n "${NAIM_VLLM_PIP_RETRIES:-}" ]]; then
    vllm_deps_build_args+=(--build-arg "VLLM_PIP_RETRIES=${NAIM_VLLM_PIP_RETRIES}")
  fi
  if [[ -n "${NAIM_VLLM_PIP_TIMEOUT:-}" ]]; then
    vllm_deps_build_args+=(--build-arg "VLLM_PIP_TIMEOUT=${NAIM_VLLM_PIP_TIMEOUT}")
  fi
  if [[ -n "${NAIM_VLLM_PIP_NO_INDEX:-}" ]]; then
    vllm_deps_build_args+=(--build-arg "VLLM_PIP_NO_INDEX=${NAIM_VLLM_PIP_NO_INDEX}")
  fi
  if [[ -n "${NAIM_VLLM_BACKEND_WHEEL:-}" ]]; then
    vllm_deps_build_args+=(--build-arg "VLLM_BACKEND_WHEEL=${NAIM_VLLM_BACKEND_WHEEL}")
  fi

  echo "building ${vllm_deps_tag}"
  build_runtime_image \
    -f "${image_context}/runtime/vllm-deps/Dockerfile" \
    "${vllm_deps_build_args[@]}" \
    -t "${vllm_deps_tag}" \
    "${image_context}"
}

try_pull_existing_voice_maker_deps_image() {
  local ref="$1"
  local source_ref=""

  if [[ "${NAIM_VOICE_MAKER_DEPS_REFRESH:-0}" =~ ^(1|true|TRUE|yes|YES|on|ON)$ ]]; then
    return 1
  fi
  if "${docker_cmd[@]}" image inspect "${ref}" >/dev/null 2>&1; then
    echo "using local Voice Maker dependency image ${ref}"
    return 0
  fi
  source_ref="${NAIM_VOICE_MAKER_DEPS_SOURCE_IMAGE:-}"
  if [[ -z "${source_ref}" ]]; then
    source_ref="$(manifest_dependency_image_ref "voice-maker-python-deps" || true)"
  fi
  if try_use_dependency_source_image "${ref}" "${source_ref}" "Voice Maker"; then
    return 0
  fi
  if ! image_ref_looks_remote "${ref}"; then
    return 1
  fi
  if ! "${docker_cmd[@]}" manifest inspect "${ref}" >/dev/null 2>&1; then
    return 1
  fi

  echo "using existing Voice Maker dependency image ${ref}"
  "${docker_cmd[@]}" pull "${ref}"
}

build_voice_maker_deps_image() {
  local -a voice_maker_deps_build_args=(--build-arg "VOICE_MAKER_DEPS_BASE_IMAGE=${gpu_base_tag}")

  if [ ! -f "${image_context}/runtime/voice-maker-deps/Dockerfile" ]; then
    return 1
  fi

  if try_pull_existing_voice_maker_deps_image "${voice_maker_deps_tag}"; then
    return 0
  fi

  prepare_voice_maker_wheelhouse_context
  voice_maker_deps_build_args+=(--build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}")
  if [[ -n "${NAIM_VLLM_BACKEND_WHEEL:-}" ]]; then
    voice_maker_deps_build_args+=(--build-arg "VLLM_BACKEND_WHEEL=${NAIM_VLLM_BACKEND_WHEEL}")
  fi
  if [[ "${voice_maker_wheelhouse_context_ready}" == "yes" ]]; then
    voice_maker_deps_build_args+=(--build-arg "VOICE_MAKER_PIP_FIND_LINKS=/runtime/voice-maker-deps/wheelhouse")
    voice_maker_deps_build_args+=(--build-arg "VOICE_MAKER_TORCH_NO_INDEX=${NAIM_VOICE_MAKER_TORCH_NO_INDEX:-1}")
  fi
  if [[ "${NAIM_VOICE_MAKER_PIP_NO_INDEX:-0}" =~ ^(1|true|TRUE|yes|YES|on|ON)$ ]]; then
    voice_maker_deps_build_args+=(--build-arg "VOICE_MAKER_PIP_NO_INDEX=1")
  fi

  echo "building ${voice_maker_deps_tag}"
  build_runtime_image \
    -f "${image_context}/runtime/voice-maker-deps/Dockerfile" \
    "${voice_maker_deps_build_args[@]}" \
    -t "${voice_maker_deps_tag}" \
    "${image_context}"
}

try_pull_existing_training_deps_image() {
  local ref="$1"
  local source_ref=""

  if [[ "${NAIM_TRAINING_DEPS_REFRESH:-0}" =~ ^(1|true|TRUE|yes|YES|on|ON)$ ]]; then
    return 1
  fi
  if "${docker_cmd[@]}" image inspect "${ref}" >/dev/null 2>&1; then
    echo "using local Training dependency image ${ref}"
    return 0
  fi
  source_ref="${NAIM_TRAINING_DEPS_SOURCE_IMAGE:-}"
  if [[ -z "${source_ref}" ]]; then
    source_ref="$(manifest_dependency_image_ref "training-python-deps" || true)"
  fi
  if try_use_dependency_source_image "${ref}" "${source_ref}" "Training"; then
    return 0
  fi
  if ! image_ref_looks_remote "${ref}"; then
    return 1
  fi
  if ! "${docker_cmd[@]}" manifest inspect "${ref}" >/dev/null 2>&1; then
    return 1
  fi

  echo "using existing Training dependency image ${ref}"
  "${docker_cmd[@]}" pull "${ref}"
}

build_training_deps_image() {
  local -a training_deps_build_args=()

  if [ ! -f "${image_context}/runtime/training-deps/Dockerfile" ]; then
    return 1
  fi

  if try_pull_existing_training_deps_image "${training_deps_tag}"; then
    return 0
  fi
  prepare_training_wheelhouse_context
  training_deps_build_args+=(--build-arg "GPU_BASE_IMAGE=${gpu_base_tag}")
  training_deps_build_args+=(--build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}")

  if [[ -n "${NAIM_TRAINING_PIP_PACKAGES:-}" ]]; then
    training_deps_build_args+=(--build-arg "TRAINING_PIP_PACKAGES=${NAIM_TRAINING_PIP_PACKAGES}")
  fi
  if [[ "${training_wheelhouse_context_ready}" == "yes" ]]; then
    training_deps_build_args+=(--build-arg "TRAINING_PIP_FIND_LINKS=/runtime/training-deps/wheelhouse")
    if [[ "${NAIM_TRAINING_PIP_NO_INDEX:-1}" =~ ^(1|true|TRUE|yes|YES|on|ON)$ ]]; then
      training_deps_build_args+=(--build-arg "TRAINING_PIP_NO_INDEX=1")
    fi
  fi
  if [[ -n "${NAIM_TRAINING_PIP_EXTRA_ARGS:-}" ]]; then
    training_deps_build_args+=(--build-arg "TRAINING_PIP_EXTRA_ARGS=${NAIM_TRAINING_PIP_EXTRA_ARGS}")
  fi

  echo "building ${training_deps_tag}"
  build_runtime_image \
    -f "${image_context}/runtime/training-deps/Dockerfile" \
    "${training_deps_build_args[@]}" \
    -t "${training_deps_tag}" \
    "${image_context}"
}

artifact_build_args=(
  --build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}"
  --build-arg "NAIM_ARTIFACT_OS=${runtime_target_os}"
  --build-arg "NAIM_ARTIFACT_ARCH=${runtime_target_arch}"
  --build-arg "NAIM_TURBOQUANT_ARTIFACT_OS=${runtime_target_os}"
  --build-arg "NAIM_TURBOQUANT_ARTIFACT_ARCH=${runtime_target_arch}"
)

verify_image_artifact() {
  local image_ref="$1"
  local image_path="$2"
  local expected_path="$3"
  local container_id=""
  local extracted_path=""
  local status=0
  local expected_root=""

  if [[ ! -f "${expected_path}" || -L "${expected_path}" ]]; then
    echo "error: expected a regular staged image artifact" >&2
    return 1
  fi
  expected_root="$(realpath -e "${image_context}/${artifact_root}")" || return 1
  expected_path="$(realpath -e "${expected_path}")" || return 1
  if [[ "${expected_path}" != "${expected_root}/"* ]]; then
    echo "error: expected image artifact is outside the staged artifact root" >&2
    return 1
  fi

  extracted_path="$(mktemp)"
  if ! container_id="$("${docker_cmd[@]}" create --entrypoint /bin/true "${image_ref}")"; then
    rm -f "${extracted_path}"
    return 1
  fi
  if ! "${docker_cmd[@]}" cp "${container_id}:${image_path}" "${extracted_path}"; then
    status=1
  elif ! cmp -s "${expected_path}" "${extracted_path}"; then
    status=1
  fi
  "${docker_cmd[@]}" rm -f "${container_id}" >/dev/null 2>&1 || true
  rm -f "${extracted_path}"
  return "${status}"
}

build_web_ui_image() {
  local temp_root
  local host_uid
  local host_gid
  mkdir -p "${image_work_root}"
  temp_root="$(mktemp -d "${image_work_root}/web-ui-image.XXXXXX")"
  host_uid="$(id -u)"
  host_gid="$(id -g)"
  cleanup_web_ui_image() {
    if ! rm -rf "${temp_root}" 2>/dev/null; then
      "${docker_cmd[@]}" run --rm \
        -v "${temp_root}:/cleanup" \
        node:20-bookworm-slim \
        chown -R "${host_uid}:${host_gid}" /cleanup >/dev/null 2>&1 || true
      rm -rf "${temp_root}" 2>/dev/null || true
    fi
  }
  trap cleanup_web_ui_image RETURN
  mkdir -p "${temp_root}/dist"
  cp "${repo_root}/runtime/web-ui/Caddyfile" "${temp_root}/Caddyfile"

  local -a helper_args=(
    run
    --rm
    -v "${repo_root}/ui/operator-react:/src:ro"
    -v "${repo_root}/runtime/training/recipes:/tmp/work/runtime/training/recipes:ro"
    -v "${temp_root}/dist:/out"
    -w /tmp/work/ui/operator-react
    node:20-bookworm-slim
    bash
    -lc
    "cp /src/package.json /src/package-lock.json /src/index.html /src/vite.config.js . && cp -R /src/src /src/public /src/scripts . && npm ci && echo 'web ui build base=${NAIM_WEB_UI_BASE_PATH:-/}' && NAIM_WEB_UI_BASE_PATH='${NAIM_WEB_UI_BASE_PATH:-/}' npm run build -- --base '${NAIM_WEB_UI_BASE_PATH:-/}' && cp -R dist/. /out/ && chown -R '${host_uid}:${host_gid}' /out/"
  )
  if [[ "$(uname -s)" == "Linux" ]]; then
    helper_args=(run --rm --security-opt apparmor=unconfined "${helper_args[@]:2}")
  fi

  "${docker_cmd[@]}" "${helper_args[@]}"

  cat > "${temp_root}/Dockerfile" <<'EOF'
FROM caddy:2.10.2-alpine

COPY Caddyfile /etc/caddy/Caddyfile
COPY dist/ /srv/

EXPOSE 8080
EOF

  build_runtime_image -f "${temp_root}/Dockerfile" -t "${web_ui_tag}" "${temp_root}"
}

echo "building ${base_tag}"
build_runtime_image \
  -f "${image_context}/runtime/base/Dockerfile" \
  -t "${base_tag}" \
  "${image_context}"

echo "building ${gpu_base_tag}"
build_runtime_image \
  -f "${image_context}/runtime/gpu-base/Dockerfile" \
  -t "${gpu_base_tag}" \
  "${image_context}"

if [[ "${dependencies_only}" == yes ]]; then
  if [[ "${skip_vllm}" != yes ]]; then
    build_vllm_deps_image
  fi
  build_voice_maker_deps_image
  if [[ "${skip_training}" != yes ]]; then
    build_training_deps_image
  fi
  echo "dependency images ready: vllm=${vllm_deps_tag} voice-maker=${voice_maker_deps_tag} training=${training_deps_tag} backend=${runtime_backend}"
  exit 0
fi

echo "building ${controller_tag}"
build_runtime_image \
  -f "${image_context}/runtime/controller/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${base_tag}" \
  -t "${controller_tag}" \
  "${image_context}"

echo "building ${hostd_tag}"
build_runtime_image \
  -f "${image_context}/runtime/hostd/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${base_tag}" \
  -t "${hostd_tag}" \
  "${image_context}"

echo "building ${infer_tag}"
build_runtime_image \
  -f "${image_context}/runtime/infer/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${gpu_base_tag}" \
  -t "${infer_tag}" \
  "${image_context}"

echo "building ${worker_tag}"
build_runtime_image \
  -f "${image_context}/runtime/worker/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${gpu_base_tag}" \
  -t "${worker_tag}" \
  "${image_context}"

if [[ "${inference_only}" == yes ]]; then
  echo "inference images ready: controller=${controller_tag} hostd=${hostd_tag} infer=${infer_tag} worker=${worker_tag} backend=${runtime_backend}"
  exit 0
fi

# vllm-python-deps needs a backend-specific vLLM wheel for non-CUDA backends
# (VLLM_BACKEND_WHEEL). Local builds without such a wheel skip the vLLM chain
# (deps, the vLLM runtime image and Voice Maker, which runs Qwen3-TTS on
# vLLM-Omni). Release builds keep the chain mandatory and fail loudly instead.
if [[ "${skip_vllm}" == yes ]]; then
    echo "Skipping ${vllm_tag} and ${vllm_deps_tag}: --skip-vllm"
elif [[ "${full_release}" == yes ]] || vllm_chain_available; then
    build_vllm_deps_image
    vllm_base_tag="${vllm_deps_tag}"
    vllm_build_args=(
      "${artifact_build_args[@]}"
      --build-arg "BASE_IMAGE=${vllm_base_tag}"
    )
    echo "building ${vllm_tag}"
    build_runtime_image \
      -f "${image_context}/runtime/vllm/Dockerfile" \
      "${vllm_build_args[@]}" \
      -t "${vllm_tag}" \
      "${image_context}"
elif [ -f "${image_context}/runtime/vllm/Dockerfile" ]; then
    echo "Skipping ${vllm_tag} and ${vllm_deps_tag}: ${runtime_backend} needs a vLLM wheel in the wheelhouse"
    echo "info: set NAIM_VLLM_BACKEND_WHEEL to the wheel file name (and NAIM_VLLM_WHEELHOUSE) to build it, or use --skip-vllm to silence this"
else
    echo "Skipping ${vllm_tag}: Dockerfile not found"
fi

echo "building ${skills_tag}"
build_runtime_image \
  -f "${image_context}/runtime/skills/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${base_tag}" \
  -t "${skills_tag}" \
  "${image_context}"

echo "building ${knowledge_tag}"
build_runtime_image \
  -f "${image_context}/runtime/knowledge/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${base_tag}" \
  -t "${knowledge_tag}" \
  "${image_context}"

echo "building ${webgateway_tag}"
build_runtime_image \
  -f "${image_context}/runtime/browsing/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${base_tag}" \
  -t "${webgateway_tag}" \
  "${image_context}"
"${script_dir}/verify-webgateway-runtime.sh" "${webgateway_tag}" "${docker_cmd[@]}"

echo "building ${interaction_tag}"
build_runtime_image \
  -f "${image_context}/runtime/interaction/Dockerfile" \
  "${artifact_build_args[@]}" \
  --build-arg "BASE_IMAGE=${base_tag}" \
  -t "${interaction_tag}" \
  "${image_context}"
# Compare the installed bytes after the runtime-library RPATH rewrite.
if ! verify_image_artifact \
    "${interaction_tag}" \
    "/runtime/bin/naim-interactiond" \
    "${image_context}/${artifact_root}/naim-interactiond"; then
  echo "warning: interaction runtime image contains a stale build artifact; rebuilding without cache" >&2
  build_runtime_image \
    --no-cache \
    -f "${image_context}/runtime/interaction/Dockerfile" \
    "${artifact_build_args[@]}" \
    --build-arg "BASE_IMAGE=${base_tag}" \
    -t "${interaction_tag}" \
    "${image_context}"
  if ! verify_image_artifact \
      "${interaction_tag}" \
      "/runtime/bin/naim-interactiond" \
      "${image_context}/${artifact_root}/naim-interactiond"; then
    echo "error: interaction runtime image artifact does not match the verified staged build" >&2
    exit 1
  fi
fi

if [ -f "${image_context}/runtime/voice/Dockerfile" ]; then
    echo "building ${voice_module_tag}"
    build_runtime_image \
      -f "${image_context}/runtime/voice/Dockerfile" \
      "${artifact_build_args[@]}" \
      --build-arg "BASE_IMAGE=${gpu_base_tag}" \
      -t "${voice_module_tag}" \
      "${image_context}"
else
    echo "Skipping ${voice_module_tag}: Dockerfile not found"
fi

# Voice Maker runs Qwen3-TTS on vLLM-Omni, so it needs the same vLLM chain as
# the vLLM runtime image.
if [[ "${skip_vllm}" == yes ]]; then
    echo "Skipping ${voice_maker_tag}: --skip-vllm"
elif [[ "${full_release}" != yes ]] && ! vllm_chain_available; then
    echo "Skipping ${voice_maker_tag}: ${runtime_backend} needs a vLLM wheel in the wheelhouse"
elif [ -f "${image_context}/runtime/voice-maker/Dockerfile" ]; then
    build_voice_maker_deps_image
    voice_maker_build_args=(--build-arg "VOICE_MAKER_DEPS_IMAGE=${voice_maker_deps_tag}")
    echo "building ${voice_maker_tag}"
    build_runtime_image \
      -f "${image_context}/runtime/voice-maker/Dockerfile" \
      "${voice_maker_build_args[@]}" \
      -t "${voice_maker_tag}" \
      "${image_context}"
else
    echo "Skipping ${voice_maker_tag}: Dockerfile not found"
fi

if [[ "${skip_training}" == "yes" ]]; then
    echo "Skipping ${training_tag}: excluded from this architecture release"
elif [ -f "${image_context}/runtime/training/Dockerfile" ]; then
    build_training_deps_image
    training_build_args=(--build-arg "TRAINING_DEPS_IMAGE=${training_deps_tag}")
    echo "building ${training_tag}"
    build_runtime_image \
      -f "${image_context}/runtime/training/Dockerfile" \
      "${training_build_args[@]}" \
      -t "${training_tag}" \
      "${image_context}"
else
    echo "Skipping ${training_tag}: Dockerfile not found"
fi

if [ -f "${image_context}/runtime/maglev-service/Dockerfile" ]; then
    echo "building ${maglev_service_tag}"
    build_runtime_image \
      -f "${image_context}/runtime/maglev-service/Dockerfile" \
      --build-arg "BASE_IMAGE=${base_tag}" \
      -t "${maglev_service_tag}" \
      "${image_context}"
else
    echo "Skipping ${maglev_service_tag}: Dockerfile not found"
fi

if [[ "${skip_web_ui}" != "yes" ]]; then
  echo "building ${web_ui_tag}"
  build_web_ui_image
fi

echo "building ${mcp_tag}"
build_runtime_image -f "${image_context}/runtime/mcp/Dockerfile" -t "${mcp_tag}" "${image_context}"

# The outbound broker of the plane (webgateway.outbound_broker). Python only,
# so it does not use the native build artifacts.
echo "building ${outbound_broker_tag}"
build_runtime_image -f "${image_context}/runtime/egress/Dockerfile" -t "${outbound_broker_tag}" "${image_context}"

# The program skill executor of the plane (skills.programs.runner_image).
# Python only, so it does not use the native build artifacts.
echo "building ${skill_runner_tag}"
build_runtime_image -f "${image_context}/runtime/skill-runner/Dockerfile" -t "${skill_runner_tag}" "${image_context}"

echo "runtime images ready"
echo "  mcp=${mcp_tag}"
echo "  outbound_broker=${outbound_broker_tag}"
echo "  skill_runner=${skill_runner_tag}"
echo "  base=${base_tag}"
echo "  gpu_base=${gpu_base_tag}"
echo "  turboquant_build=${turboquant_build_dir}"
echo "  controller=${controller_tag}"
echo "  hostd=${hostd_tag}"
echo "  infer=${infer_tag}"
echo "  worker=${worker_tag}"
echo "  vllm=${vllm_tag}"
echo "  skills=${skills_tag}"
echo "  knowledge=${knowledge_tag}"
echo "  webgateway=${webgateway_tag}"
echo "  interaction=${interaction_tag}"
echo "  voice_module=${voice_module_tag}"
echo "  voice_maker=${voice_maker_tag}"
echo "  voice_maker_deps=${voice_maker_deps_tag}"
echo "  training=${training_tag}"
echo "  training_deps=${training_deps_tag}"
echo "  maglev_service=${maglev_service_tag}"
if [[ "${skip_web_ui}" != "yes" ]]; then
  echo "  web_ui=${web_ui_tag}"
fi

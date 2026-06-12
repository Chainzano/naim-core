ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64
ARG VLLM_PIP_PACKAGE=vllm
ARG VLLM_PIP_PACKAGES="vllm ray"
ARG VLLM_PIP_EXTRA_ARGS=
ARG VLLM_PIP_RETRIES=20
ARG VLLM_PIP_TIMEOUT=180
ARG VLLM_PIP_FIND_LINKS=/runtime/vllm/wheelhouse
ARG VLLM_PIP_NO_INDEX=0

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN --mount=type=cache,target=/root/.cache/pip \
    --mount=type=bind,source=runtime/vllm/wheelhouse,target=/runtime/vllm/wheelhouse,ro \
    apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends --no-install-suggests \
      ca-certificates \
      curl \
      libgomp1 \
      python3 \
      python3-pip \
      python3-venv \
       \
    && packages="${VLLM_PIP_PACKAGES:-${VLLM_PIP_PACKAGE}}" \
    && pip_args=( \
      --break-system-packages \
      --prefer-binary \
      --retries "${VLLM_PIP_RETRIES}" \
      --timeout "${VLLM_PIP_TIMEOUT}" \
    ) \
    && if [[ -d "${VLLM_PIP_FIND_LINKS}" ]] && compgen -G "${VLLM_PIP_FIND_LINKS}/*.whl" >/dev/null; then \
      pip_args+=(--find-links "${VLLM_PIP_FIND_LINKS}"); \
      if [[ "${VLLM_PIP_NO_INDEX}" =~ ^(1|true|TRUE|yes|YES|on|ON)$ ]]; then \
        pip_args+=(--no-index); \
      fi; \
    fi \
    && python3 -m pip install "${pip_args[@]}" ${VLLM_PIP_EXTRA_ARGS} ${packages} \
    && rm -rf /var/lib/apt/lists/*

COPY runtime/infer /runtime/infer
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-inferctl /runtime/bin/naim-inferctl

RUN chmod +x /runtime/infer/entrypoint.sh /runtime/infer/inferctl.sh /runtime/bin/naim-inferctl \
    && ldconfig

WORKDIR /runtime

ARG GPU_BASE_IMAGE=naim/gpu-base-runtime:dev
FROM ${GPU_BASE_IMAGE}

ARG VLLM_PIP_PACKAGE=vllm==0.26.0
ARG VLLM_PIP_PACKAGES="vllm==0.26.0 transformers==5.13.0 ray==2.56.1 llguidance==1.7.6"
ARG VLLM_PIP_EXTRA_ARGS=
ARG VLLM_PIP_RETRIES=20
ARG VLLM_PIP_TIMEOUT=180
ARG VLLM_PIP_FIND_LINKS=/runtime/vllm/wheelhouse
ARG VLLM_PIP_NO_INDEX=0

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

COPY runtime/infer/vllm/naim_vllm_runtime_contract.py /runtime/validation/naim_vllm_runtime_contract.py

RUN --mount=type=cache,id=naim-vllm-pip-cache,target=/root/.cache/pip \
    --mount=type=bind,source=runtime/vllm/wheelhouse,target=/runtime/vllm/wheelhouse,ro \
    apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends --no-install-suggests \
      bash \
      ca-certificates \
      curl \
      libgomp1 \
      python3 \
      python3-pip \
      python3-venv \
      tini \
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
        VLLM_PIP_EXTRA_ARGS=; \
      fi; \
    fi \
    && python3 -m pip install "${pip_args[@]}" ${VLLM_PIP_EXTRA_ARGS} ${packages} \
    && python3 /runtime/validation/naim_vllm_runtime_contract.py \
      --vllm-version 0.26.0 \
      --transformers-version 5.13.0 \
      --ray-version 2.56.1 \
      --llguidance-version 1.7.6 \
    && rm -rf /var/lib/apt/lists/*

ENV LANG=C.UTF-8
ENV LC_ALL=C.UTF-8

ENTRYPOINT ["/usr/bin/tini", "--"]

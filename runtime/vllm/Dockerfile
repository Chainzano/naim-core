ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64
ARG VLLM_PIP_PACKAGE=vllm
ARG VLLM_PIP_EXTRA_ARGS=
ARG VLLM_PIP_RETRIES=20
ARG VLLM_PIP_TIMEOUT=180

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN --mount=type=cache,target=/root/.cache/pip \
    apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends --no-install-suggests \
      ca-certificates \
      curl \
      libgomp1 \
      python3 \
      python3-pip \
      python3-venv \
       \
    && python3 -m pip install --break-system-packages --prefer-binary \
      --retries "${VLLM_PIP_RETRIES}" \
      --timeout "${VLLM_PIP_TIMEOUT}" \
      ${VLLM_PIP_EXTRA_ARGS} "${VLLM_PIP_PACKAGE}" \
    && rm -rf /var/lib/apt/lists/*

COPY runtime/infer /runtime/infer
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-inferctl /runtime/bin/naim-inferctl

RUN chmod +x /runtime/infer/entrypoint.sh /runtime/infer/inferctl.sh /runtime/bin/naim-inferctl \
    && ldconfig

WORKDIR /runtime

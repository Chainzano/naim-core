ARG BASE_IMAGE=naim/vllm-python-deps:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends --no-install-suggests \
      g++ \
      gcc \
      python3-dev \
    && rm -rf /var/lib/apt/lists/*

COPY runtime/infer /runtime/infer
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-inferctl /runtime/bin/naim-inferctl

RUN chmod +x /runtime/infer/entrypoint.sh /runtime/infer/inferctl.sh /runtime/bin/naim-inferctl \
    && ldconfig

WORKDIR /runtime

ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      bash \
    && rm -rf /var/lib/apt/lists/*

COPY runtime/skills /runtime/skills
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-skillsd /runtime/bin/naim-skillsd

RUN chmod +x /runtime/skills/entrypoint.sh /runtime/bin/naim-skillsd

WORKDIR /runtime

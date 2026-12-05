ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN command -v bash

COPY runtime/skills /runtime/skills
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/runtime-libs/ /runtime/bin/runtime-libs/
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-skillsd /runtime/bin/naim-skillsd
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-officed /runtime/bin/naim-officed

RUN chmod +x /runtime/skills/entrypoint.sh /runtime/bin/naim-skillsd /runtime/bin/naim-officed

WORKDIR /runtime

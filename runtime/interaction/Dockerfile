ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN command -v bash \
    && command -v curl

COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/runtime-libs/ /runtime/bin/runtime-libs/
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-interactiond /runtime/bin/naim-interactiond

RUN chmod +x /runtime/bin/naim-interactiond

WORKDIR /runtime

EXPOSE 18110

ENTRYPOINT ["/runtime/bin/naim-interactiond"]

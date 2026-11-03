ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64

ENV MALLOC_ARENA_MAX=4 \
    MALLOC_TRIM_THRESHOLD_=131072

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      bash \
    && rm -rf /var/lib/apt/lists/*

COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/runtime-libs/ /runtime/bin/runtime-libs/
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-knowledged /runtime/bin/naim-knowledged

RUN chmod +x /runtime/bin/naim-knowledged \
    && mkdir -p /naim/knowledge

WORKDIR /runtime

EXPOSE 18200

ENTRYPOINT ["/runtime/bin/naim-knowledged"]

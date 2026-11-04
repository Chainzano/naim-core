ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      bash \
      curl \
      python3 \
      python3-venv \
      libasound2t64 \
      libatk-bridge2.0-0 \
      libatk1.0-0 \
      libatspi2.0-0 \
      libcairo2 \
      libcups2t64 \
      libdbus-1-3 \
      libdrm2 \
      libgbm1 \
      libglib2.0-0 \
      libgtk-3-0 \
      libnspr4 \
      libnss3 \
      libpango-1.0-0 \
      libx11-6 \
      libx11-xcb1 \
      libxcb-dri3-0 \
      libxcb1 \
      libxcomposite1 \
      libxdamage1 \
      libxext6 \
      libxfixes3 \
      libxkbcommon0 \
      libxrandr2 \
      libxshmfence1 \
    && rm -rf /var/lib/apt/lists/*

RUN python3 -m venv /runtime/webgateway-venv \
    && /runtime/webgateway-venv/bin/pip install --no-cache-dir ddgs==9.16.0

COPY runtime/browsing /runtime/browsing
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/runtime-libs/ /runtime/bin/runtime-libs/
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-webgatewayd /runtime/bin/naim-webgatewayd

COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/cef/ /runtime/bin/
ENV LD_LIBRARY_PATH=/runtime/bin

RUN chmod +x \
      /runtime/browsing/entrypoint.sh \
      /runtime/bin/naim-webgatewayd

WORKDIR /runtime

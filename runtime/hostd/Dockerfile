FROM ubuntu:26.04
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      bash \
      ca-certificates \
      curl \
      docker.io \
      e2fsprogs \
      iproute2 \
      tini \
      util-linux \
    && (DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends docker-compose-v2 \
        || DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends docker-compose-plugin) \
    && rm -rf /var/lib/apt/lists/*

COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-hostd /runtime/bin/naim-hostd
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-node /runtime/bin/naim-node

RUN chmod +x /runtime/bin/naim-hostd /runtime/bin/naim-node \
    && mkdir -p /naim/state /naim/runtime /naim/storage

WORKDIR /naim

ENTRYPOINT ["/usr/bin/tini", "--", "/runtime/bin/naim-node"]
CMD ["run", "hostd", "--foreground", "--skip-systemctl"]

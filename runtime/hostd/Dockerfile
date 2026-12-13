ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64
ARG NAIM_RUNTIME_BACKEND=cpu
ARG NAIM_HUGGING_FACE_CLIENT_VERSION=1.26.0

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

# ROCm: AMD SMI (GPU telemetry) loads libdrm_amdgpu at run time.
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      bash \
      ca-certificates \
      curl \
      docker.io \
      e2fsprogs \
      iproute2 \
      libarchive13t64 \
      nftables \
      python3-venv \
      tini \
      util-linux \
    && if [ "${NAIM_RUNTIME_BACKEND}" = vulkan ]; then \
         DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends libvulkan1 mesa-vulkan-drivers; \
       fi \
    && if [ "${NAIM_RUNTIME_BACKEND}" = rocm ]; then \
         DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends libdrm-amdgpu1; \
       fi \
    && (DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends docker-compose-v2 \
        || DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends docker-compose-plugin) \
    && rm -rf /var/lib/apt/lists/*

COPY runtime/common/install-huggingface-client.sh /tmp/install-huggingface-client.sh
RUN sh /tmp/install-huggingface-client.sh /opt/naim/huggingface "${NAIM_HUGGING_FACE_CLIENT_VERSION}" \
    && rm /tmp/install-huggingface-client.sh
ENV NAIM_HF_CLI_PATH=/opt/naim/huggingface/bin/hf
ENV HF_HOME=/opt/naim/hostd/huggingface

COPY runtime/common/hugging_face_auth.py /runtime/common/hugging_face_auth.py

# Hostd runs this helper only when root owns it and group and others cannot
# write it. Set the mode here: the CI checkout can be group-writable.
COPY --chmod=0644 scripts/naim-runtime-network.py /usr/lib/naim/security/runtime-network.py
COPY --chmod=0644 scripts/naim-skill-runner-cgroup.py /usr/lib/naim/security/skill-runner-cgroup.py
# Docker Compose reads the seccomp profile of the skill runner in hostd.
COPY --chmod=0644 scripts/security/naim-skill-runner.seccomp.json /etc/naim/security/naim-skill-runner.seccomp.json

COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/runtime-libs/ /runtime/bin/runtime-libs/
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-hostd /runtime/bin/naim-hostd
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-node /runtime/bin/naim-node

RUN chmod +x /runtime/bin/naim-hostd /runtime/bin/naim-node \
    && mkdir -p /naim/state /naim/runtime /naim/storage

WORKDIR /naim

ENTRYPOINT ["/usr/bin/tini", "--", "/runtime/bin/naim-node"]
CMD ["run", "hostd", "--foreground", "--skip-systemctl"]

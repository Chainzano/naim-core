ARG BASE_IMAGE=naim/base-runtime:dev
FROM ${BASE_IMAGE}
LABEL com.naim.canonical-skills-format="rocksdb-v1"
ARG NAIM_ARTIFACT_OS=linux
ARG NAIM_ARTIFACT_ARCH=x64
ARG NAIM_HUGGING_FACE_CLIENT_VERSION=1.26.0

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
      bash \
      ca-certificates \
      curl \
      libssl3t64 \
      openssh-client \
      python3-venv \
      tini \
    && rm -rf /var/lib/apt/lists/*

COPY runtime/common/install-huggingface-client.sh /tmp/install-huggingface-client.sh
RUN sh /tmp/install-huggingface-client.sh /opt/naim/huggingface "${NAIM_HUGGING_FACE_CLIENT_VERSION}" \
    && rm /tmp/install-huggingface-client.sh
ENV NAIM_HF_CLI_PATH=/opt/naim/huggingface/bin/hf
ENV HF_HOME=/naim/state/huggingface

COPY runtime/common/skills/ /runtime/mcp/skills/
RUN python3 -c "import pathlib,zipfile; root=pathlib.Path('/runtime/mcp/skills'); z=zipfile.ZipFile('/runtime/mcp/naim-mcp.zip','w',zipfile.ZIP_DEFLATED); [z.write(p,p.relative_to(root)) for p in sorted(root.rglob('*')) if p.is_file()]; z.close()"

COPY runtime/common/hugging_face_auth.py /runtime/common/hugging_face_auth.py

COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/runtime-libs/ /runtime/bin/runtime-libs/
COPY build/${NAIM_ARTIFACT_OS}/${NAIM_ARTIFACT_ARCH}/naim-controller /runtime/bin/naim-controller

RUN chmod +x /runtime/bin/naim-controller \
    && mkdir -p /naim/state /naim/artifacts

WORKDIR /naim

EXPOSE 18080 18082

ENTRYPOINT ["/usr/bin/tini", "--", "/runtime/bin/naim-controller"]
CMD ["serve", "--db", "/naim/state/controller.sqlite", "--artifacts-root", "/naim/artifacts", "--listen-host", "0.0.0.0", "--listen-port", "18080"]

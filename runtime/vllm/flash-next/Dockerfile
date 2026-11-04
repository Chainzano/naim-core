ARG NAIM_RUNTIME_IMAGE
FROM ${NAIM_RUNTIME_IMAGE} AS naim_runtime

FROM vllm/vllm-openai:qwen38-flash-next-x86_64-cu130@sha256:0aea30240f3e3d9ffae8526643950e170eb5fa07fc427016a9dd90892afa2aa3

COPY --from=naim_runtime /runtime/infer /runtime/infer
COPY --from=naim_runtime /runtime/bin/naim-inferctl /runtime/bin/naim-inferctl
COPY --from=naim_runtime /runtime/bin/runtime-libs/ /runtime/bin/runtime-libs/
COPY --from=naim_runtime /usr/bin/tini /usr/bin/tini
COPY runtime/vllm/flash-next/patch_runtime.py /tmp/patch_runtime.py

RUN python3 /tmp/patch_runtime.py \
    && python3 -m py_compile \
      /usr/local/lib/python3.12/dist-packages/vllm/models/qwen3_8_flash_next/nvidia/ple_layer.py \
      /usr/local/lib/python3.12/dist-packages/vllm/model_executor/layers/quantization/modelopt.py \
    && chmod +x /runtime/infer/entrypoint.sh /runtime/infer/inferctl.sh /runtime/bin/naim-inferctl \
    && rm /tmp/patch_runtime.py \
    && ldconfig \
    && ldd /runtime/bin/naim-inferctl > /tmp/naim-inferctl.ldd \
    && ! grep 'not found' /tmp/naim-inferctl.ldd | grep -v 'libcuda.so.1' \
    && rm /tmp/naim-inferctl.ldd

WORKDIR /runtime
ENTRYPOINT ["/usr/bin/tini", "--", "/runtime/infer/entrypoint.sh"]

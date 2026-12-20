# MTP draft vocabularies

The infer image copies this folder to `/runtime/infer/draft-vocab/`.

A draft vocabulary file lists token ids, one id on each line, most frequent
first. The control tokens of the model come first. With the Strix Halo Vulkan
build of llama.cpp, `LLAMA_DRAFT_VOCAB` makes the MTP draft head score only
these tokens. The target model still scores the full vocabulary and checks
each draft. Thus the file changes the draft acceptance rate and the speed, not
the output.

| File | Tokenizer | Ids |
|---|---|---|
| `qwen4.txt` | Qwen4 (248,320 tokens, 33 control tokens) | 52,573 |

`qwen4.txt` counts 20.3 million tokens of NAIM documentation, NAIM source
code and llama.cpp source code (English, Russian and code). Use a file only
with a model of the same tokenizer. A file of another tokenizer gives wrong
drafts.

## Strix Halo Vulkan build

The speedups are in the `qwen4-strix-halo` branch of
`https://github.com/sudoingX/llama.cpp` (Vulkan kernels and fusions for
Qwen4). Stock llama.cpp ignores all switches below except
`GGML_VK_MAX_NODES_PER_SUBMIT`, so a plane can also have CUDA or ROCm nodes.

A release builds the Vulkan set with this branch
(`scripts/ci/buildhost-build-push-vulkan.sh`) and publishes it in the release
manifest as `infer-runtime-vulkan` and `worker-runtime-vulkan`. A plane runs it
on a node with:

```json
"runtime": {"gpu_backend": "cuda", "gpu_backend_by_node": {"gpu02": "vulkan"}},
"infer": {"backend_images": {"vulkan": "<infer-runtime-vulkan of the release>"}},
"worker": {"backend_images": {"vulkan": "<worker-runtime-vulkan of the release>"},
           "gpu_devices": ["/dev/dri/renderD128"]}
```

The node must run the Vulkan image of `naim-cli` (`naim-cli-vulkan` of its
release): the controller refuses a Vulkan worker on a node that reports another
backend. To build the set on a host:

```bash
NAIM_ENABLE_VULKAN=ON NAIM_ENABLE_CUDA=OFF NAIM_ENABLE_ROCM=OFF NAIM_BACKEND_AUTO_DETECT=OFF \
NAIM_BUILD_TYPE=Release \
NAIM_CMAKE_ARGS="-DNAIM_LLAMA_CPP_GIT_REPOSITORY=https://github.com/sudoingX/llama.cpp.git -DNAIM_LLAMA_CPP_GIT_TAG=b3031b9ca11d2e0b7d24b6ab65bed3c8f167f8c8" \
scripts/build-runtime-images.sh --inference-only
```

Set these variables in `infer.env` of the plane:

```text
LLAMA_DRAFT_VOCAB=/runtime/infer/draft-vocab/qwen4.txt
LLAMA_DRAFT_VOCAB_N=65536
LLAMA_DRAFT_HEAD_TYPE=q4_0
LLAMA_DRAFT_LAYER_TYPE=q4_0
LLAMA_DRAFT_ATTN_WINDOW=32768
LLAMA_MTP_TWO_SCHED=1
LLAMA_MTP_EH_SPLIT=1
LLAMA_SPEC_PROMPT_SKIP=1
GGML_VK_MMVID_DEDUP=1
GGML_VK_DEDUP_MAX_COLS=5
GGML_VK_RM_STDQ_N=2
GGML_VK_RM_STDQ_DEDUP=2
GGML_VK_RM_STDQ_DEDUP_SMALLK=8
GGML_VK_HC_FUSE=3
GGML_VK_HC_DOWN_RM=1
GGML_VK_MAX_NODES_PER_SUBMIT=30
GGML_VK_LI_DEC=1
GGML_VK_LI_BT=64
GGML_VK_LI_RBP=1
GGML_VK_QSA_LIST=1
GGML_VK_FA_FLIP_HEADPACK=1
GGML_VK_TOPK_RADIX_ROWS=64
GGML_VK_TOPK_CHUNKED=8192
GGML_VK_GRAPH_OPT_WINDOW=64
GGML_VK_FUSE_RMS_SCALE=1
GGML_VK_FUSE_RMS_MUL_MUL=1
LLAMA_GDN_CONV_STRIDED=1
LLAMA_UBATCH_ALIGN=512
GGML_VK_SPLITK_REF_N=512
GGML_VK_GDN_CM_MIN=1000000
LLAMA_UBATCH_MASK_CAP=1
```

Use MTP with two draft tokens (`--spec-type draft-mtp --spec-draft-n-max 2`).
The kernel switches give the same logits as the branch without them.

## Make a file again

```bash
python3 scripts/build-draft-vocab.py --model MODEL.gguf \
  --tokenizer LLAMA_CPP/build/bin/llama-tokenize --gguf-py LLAMA_CPP/gguf-py \
  --out runtime/infer/draft-vocab/qwen4.txt CORPUS_FOLDER...
```

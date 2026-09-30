#!/usr/bin/env python3
"""Adapt the pinned vLLM image for an NVFP4 body with an FP8 PLE table."""

from pathlib import Path


VLLM_ROOT = Path("/usr/local/lib/python3.12/dist-packages/vllm")


def replace_once(path, old, new):
    source = path.read_text()
    count = source.count(old)
    if count != 1:
        raise RuntimeError(f"expected one patch anchor in {path}, found {count}")
    path.write_text(source.replace(old, new))


def replace_in_class_once(path, class_header, old, new):
    source = path.read_text()
    start = source.index(class_header)
    end = source.find("\nclass ", start + len(class_header))
    if end < 0:
        end = len(source)
    section = source[start:end]
    count = section.count(old)
    if count != 1:
        raise RuntimeError(f"expected one patch anchor in {class_header}, found {count}")
    path.write_text(source[:start] + section.replace(old, new) + source[end:])


ple_path = VLLM_ROOT / "models/qwen3_8_flash_next/nvidia/ple_layer.py"
replace_once(ple_path, "import math\n", "import math\nimport os\n")
replace_once(
    ple_path,
    "    if not isinstance(quant_config, Fp8Config):\n        return None\n",
    "    if os.environ.get('PLE_QUANT_OVERRIDE') == 'fp8':\n"
    "        return Qwen3_8FlashNextPLEFp8EmbeddingMethod()\n\n"
    "    if not isinstance(quant_config, Fp8Config):\n        return None\n",
)

modelopt_path = VLLM_ROOT / "model_executor/layers/quantization/modelopt.py"
replace_in_class_once(
    modelopt_path,
    "class ModelOptMxFp8LinearMethod(LinearMethodBase):",
    "        output_size_per_partition = sum(output_partition_sizes)\n"
    "        weight_loader = extra_weight_attrs.get(\"weight_loader\")\n",
    "        output_size_per_partition = sum(output_partition_sizes)\n"
    "        if (\n"
    "            output_size_per_partition < 128\n"
    "            or output_size_per_partition % 32 != 0\n"
    "            or input_size_per_partition < 128\n"
    "            or input_size_per_partition % 32 != 0\n"
    "        ):\n"
    "            from vllm.model_executor.kernels.linear.mxfp8.Mxfp8LinearKernel import (\n"
    "                Mxfp8LinearLayerConfig,\n"
    "            )\n"
    "            from vllm.model_executor.kernels.linear.mxfp8.emulation import (\n"
    "                EmulationMxfp8LinearKernel,\n"
    "            )\n\n"
    "            self.kernel = EmulationMxfp8LinearKernel(Mxfp8LinearLayerConfig())\n"
    "        weight_loader = extra_weight_attrs.get(\"weight_loader\")\n",
)

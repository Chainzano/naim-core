#!/usr/bin/env python3
"""Tests for the vLLM Transformers tokenizer compatibility layer."""

from __future__ import annotations

import importlib.util
import sys
import types
import unittest
from pathlib import Path
from unittest import mock


MODULE_PATH = (
    Path(__file__).resolve().parents[1]
    / "runtime"
    / "infer"
    / "vllm"
    / "naim_transformers_compat.py"
)
REPOSITORY_ROOT = Path(__file__).resolve().parents[1]
RUNTIME_CONTRACT_PATH = (
    REPOSITORY_ROOT
    / "runtime"
    / "infer"
    / "vllm"
    / "naim_vllm_runtime_contract.py"
)
VLLM_PACKAGE_SET = (
    "vllm==0.26.0 transformers==5.13.0 ray==2.56.1 llguidance==1.7.6"
)


def load_module():
    spec = importlib.util.spec_from_file_location("naim_transformers_compat_test", MODULE_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load compatibility module: {MODULE_PATH}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def fake_transformers_modules(fast_tokenizer):
    root = types.ModuleType("transformers")
    root.__path__ = []
    root.PreTrainedTokenizerFast = fast_tokenizer

    models = types.ModuleType("transformers.models")
    models.__path__ = []
    auto = types.ModuleType("transformers.models.auto")
    auto.__path__ = []
    tokenization_auto = types.ModuleType(
        "transformers.models.auto.tokenization_auto"
    )
    tokenization_auto.tokenizer_class_from_name = lambda name: (
        str if name == "ExistingTokenizer" else None
    )
    auto.tokenization_auto = tokenization_auto
    return {
        "transformers": root,
        "transformers.models": models,
        "transformers.models.auto": auto,
        "transformers.models.auto.tokenization_auto": tokenization_auto,
    }


class TransformersCompatibilityTests(unittest.TestCase):
    def test_runtime_and_release_paths_pin_supported_transformers_major(self):
        # The pinned package set lives in the vLLM dependency Dockerfile as the
        # single source of truth; CI and release scripts read it from there.
        dockerfile = (
            REPOSITORY_ROOT / "runtime" / "vllm-deps" / "Dockerfile.in"
        ).read_text(encoding="utf-8")
        self.assertIn(VLLM_PACKAGE_SET, dockerfile)

        ci_script = (
            REPOSITORY_ROOT / "scripts" / "ci" / "buildhost-build-common.sh"
        ).read_text(encoding="utf-8")
        self.assertIn("naim_ci_dockerfile_arg_default", ci_script)
        self.assertIn("VLLM_PIP_PACKAGES", ci_script)

    def test_dependency_image_runs_the_upstream_runtime_contract(self):
        # The generated runtime/vllm-deps/Dockerfile is not committed; the
        # template is the source of truth for the build.
        text = (
            REPOSITORY_ROOT / "runtime" / "vllm-deps" / "Dockerfile.in"
        ).read_text(encoding="utf-8")
        self.assertIn("naim_vllm_runtime_contract.py", text)
        self.assertIn("--vllm-version 0.26.0", text)
        self.assertIn("--transformers-version 5.13.0", text)
        self.assertIn("--ray-version 2.56.1", text)
        self.assertIn("--llguidance-version 1.7.6", text)

        compile(
            RUNTIME_CONTRACT_PATH.read_text(encoding="utf-8"),
            str(RUNTIME_CONTRACT_PATH),
            "exec",
        )

    def test_runtime_build_and_release_are_fail_closed(self):
        build_script = (
            REPOSITORY_ROOT / "scripts" / "build-runtime-images.sh"
        ).read_text(encoding="utf-8")
        release_script = (
            REPOSITORY_ROOT / "scripts" / "release" / "build-and-push-images.sh"
        ).read_text(encoding="utf-8")

        self.assertNotIn("if build_vllm_deps_image; then", build_script)
        self.assertIn("build_vllm_deps_image", build_script)
        self.assertIn("validating ${vllm_ref} before publication", release_script)
        self.assertIn('scripts/verify-inference-role.sh" "${vllm_ref}" vllm', release_script)
        verifier = (REPOSITORY_ROOT / "scripts/verify-inference-role.sh").read_text(encoding="utf-8")
        self.assertIn("/runtime/validation/naim_vllm_runtime_contract.py", verifier)

    def test_vllm_runtime_compatibility_modules_are_shipped(self):
        runtime_root = REPOSITORY_ROOT / "runtime" / "infer" / "vllm"
        sitecustomize = (runtime_root / "sitecustomize.py").read_text(encoding="utf-8")
        entrypoint = (runtime_root / "naim_vllm_entrypoint.py").read_text(
            encoding="utf-8"
        )
        self.assertIn("install_language_model_only_weight_filter", sitecustomize)
        self.assertIn("install_turboquant_cache_shape_compat", sitecustomize)
        self.assertIn("export_kv_cache_dtype()", sitecustomize)
        self.assertIn("install_language_model_only_weight_filter", entrypoint)

    def test_vllm_runtime_image_can_compile_and_reuse_flashinfer_kernels(self):
        cmake = (REPOSITORY_ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
        dockerfile = (
            REPOSITORY_ROOT / "runtime" / "vllm" / "Dockerfile.in"
        ).read_text(encoding="utf-8")

        # The JIT package list moved out of CMake into the Dockerfile template.
        self.assertNotIn("NAIM_VLLM_JIT_SYSTEM_PACKAGES", cmake)
        # The CUDA base image (upstream vLLM) brings the JIT toolchain; the
        # build checks that it is present instead of installing a second one.
        self.assertIn('cuda) naim_jit_packages="" ;;', dockerfile)
        for check in (
            "command -v g++",
            "command -v nvcc",
            "test -r /usr/local/cuda/include/curand.h",
            "test -r /usr/local/cuda/include/curand_kernel.h",
            "/Python.h",
        ):
            self.assertIn(check, dockerfile)

    def test_installs_named_fast_tokenizer_compatibility_class(self):
        class FakeFastTokenizer:
            pass

        modules = fake_transformers_modules(FakeFastTokenizer)
        fake_transformers = modules["transformers"]
        tokenization_auto = modules[
            "transformers.models.auto.tokenization_auto"
        ]

        with mock.patch.dict(sys.modules, modules):
            installed = load_module().install_tokenizers_backend_compat()

        self.assertTrue(installed)
        self.assertEqual(fake_transformers.TokenizersBackend.__name__, "TokenizersBackend")
        self.assertEqual(fake_transformers.TokenizersBackend.__module__, "transformers")
        self.assertTrue(issubclass(fake_transformers.TokenizersBackend, FakeFastTokenizer))
        self.assertIs(
            tokenization_auto.tokenizer_class_from_name("TokenizersBackend"),
            fake_transformers.TokenizersBackend,
        )
        self.assertIs(
            tokenization_auto.tokenizer_class_from_name("ExistingTokenizer"),
            str,
        )

    def test_preserves_native_tokenizers_backend(self):
        class NativeTokenizer:
            pass

        fake_transformers = types.ModuleType("transformers")
        fake_transformers.TokenizersBackend = NativeTokenizer

        with mock.patch.dict(sys.modules, {"transformers": fake_transformers}):
            installed = load_module().install_tokenizers_backend_compat()

        self.assertFalse(installed)
        self.assertIs(fake_transformers.TokenizersBackend, NativeTokenizer)

    def test_rejects_runtime_without_fast_tokenizer_support(self):
        fake_transformers = types.ModuleType("transformers")

        with mock.patch.dict(sys.modules, {"transformers": fake_transformers}):
            with self.assertRaisesRegex(RuntimeError, "PreTrainedTokenizerFast"):
                load_module().install_tokenizers_backend_compat()


if __name__ == "__main__":
    unittest.main()

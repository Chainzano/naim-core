#!/usr/bin/env python3

from __future__ import annotations

import contextlib
import io
import os
import runpy
import sys
import types
import unittest
from pathlib import Path
from unittest import mock


HOOK_ROOT = Path(__file__).resolve().parents[1] / "runtime" / "infer" / "vllm"
sys.path.insert(0, str(HOOK_ROOT))

import naim_vllm_inkling_thinking_blocks as hook


class StarFormat:
    def __init__(self, *, content):
        self.content = content


class RepeatFormat:
    def __init__(self, *, min, max, content):
        self.min = min
        self.max = max
        self.content = content


class OtherStarFormat(StarFormat):
    """A class with the same name from a different module."""


def _runtime_modules(parser_class=StarFormat, has_repeat=True):
    names = (
        "vllm",
        "vllm.parser",
        "vllm.parser.inkling",
        "xgrammar",
        "xgrammar.structural_tag",
    )
    modules = {name: types.ModuleType(name) for name in names}
    for name, module in modules.items():
        parent, _, child = name.rpartition(".")
        if parent:
            setattr(modules[parent], child, module)
    modules["xgrammar.structural_tag"].StarFormat = StarFormat
    if has_repeat:
        modules["xgrammar.structural_tag"].RepeatFormat = RepeatFormat
    if parser_class is not None:
        modules["vllm.parser.inkling"].StarFormat = parser_class
    return modules


def _run_sitecustomize(modules):
    """Run sitecustomize.py with the other hooks replaced, and return its log."""

    other_hooks = {
        "naim_transformers_compat": ("install_tokenizers_backend_compat",),
        "naim_vllm_language_model_only": (
            "install_language_model_only_weight_filter",
        ),
        "naim_vllm_turboquant_compat": (
            "export_kv_cache_dtype",
            "install_turboquant_cache_shape_compat",
        ),
    }
    replaced = dict(modules)
    for name, functions in other_hooks.items():
        replaced[name] = types.ModuleType(name)
        for function in functions:
            setattr(replaced[name], function, mock.Mock(return_value=False))
    log = io.StringIO()
    with (
        mock.patch.dict(sys.modules, replaced),
        mock.patch.dict(os.environ, {"NAIM_VLLM_FP8_SCALE_POLICY": "disabled"}),
        contextlib.redirect_stderr(log),
    ):
        runpy.run_path(str(HOOK_ROOT / "sitecustomize.py"))
    return log.getvalue()


class InklingThinkingBlockTests(unittest.TestCase):
    def assert_limited(self, modules):
        block = object()
        limited = modules["vllm.parser.inkling"].StarFormat(content=block)
        self.assertIsInstance(limited, RepeatFormat)
        self.assertEqual((limited.min, limited.max), (0, 4))
        self.assertIs(limited.content, block)

    def test_limit_applies_only_to_the_inkling_parser(self):
        modules = _runtime_modules()
        with mock.patch.dict(sys.modules, modules):
            self.assertTrue(hook.install_inkling_thinking_block_limit())
            self.assertFalse(hook.install_inkling_thinking_block_limit())

        self.assert_limited(modules)
        self.assertIs(modules["xgrammar.structural_tag"].StarFormat, StarFormat)

    def test_unsupported_builds_keep_the_parser(self):
        unsupported = {
            "different class": _runtime_modules(parser_class=OtherStarFormat),
            "no class": _runtime_modules(parser_class=None),
            "no RepeatFormat": _runtime_modules(has_repeat=False),
        }
        for name, modules in unsupported.items():
            with self.subTest(name=name):
                parser = modules["vllm.parser.inkling"]
                before = dict(vars(parser))
                with mock.patch.dict(sys.modules, modules):
                    with self.assertRaises((RuntimeError, AttributeError, ImportError)):
                        hook.install_inkling_thinking_block_limit()
                self.assertEqual(vars(parser), before)

    def test_sitecustomize_installs_the_limit(self):
        modules = _runtime_modules()
        log = _run_sitecustomize(modules)
        self.assertIn("installed Inkling 2 thinking block limit: 4", log)
        self.assert_limited(modules)

    def test_sitecustomize_continues_and_logs_a_missing_limit(self):
        unsupported = {
            "class": _runtime_modules(parser_class=OtherStarFormat),
            # vLLM 0.26 has an Inkling parser without StarFormat.
            "no class": _runtime_modules(parser_class=None),
            "no RepeatFormat": _runtime_modules(has_repeat=False),
            # None in sys.modules makes the import fail.
            "parser": _runtime_modules() | {"vllm.parser": None},
            "xgrammar": _runtime_modules() | {"xgrammar.structural_tag": None},
        }
        for name, modules in unsupported.items():
            with self.subTest(name=name):
                log = _run_sitecustomize(modules)
                self.assertIn(
                    "warning: Inkling 2 thinking block limit is not installed", log
                )
                self.assertNotIn("installed Inkling 2 thinking block limit:", log)


if __name__ == "__main__":
    unittest.main()

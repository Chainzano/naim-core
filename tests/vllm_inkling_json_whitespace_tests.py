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

import naim_vllm_inkling_json_whitespace as hook


class JSONSchemaFormat:
    """The part of the xgrammar 0.2.9 format that the hook uses."""

    model_fields = {"json_schema": None, "max_whitespace_cnt": None}

    def __init__(self, max_whitespace_cnt=None):
        self.max_whitespace_cnt = max_whitespace_cnt


class FormatWithoutLimit:
    """An xgrammar format before the field. It refuses the field as Pydantic does."""

    __slots__ = ()
    model_fields = {"json_schema": None}


class RegexFormat:
    max_whitespace_cnt = None


def _structured_outputs_to_format(params):
    return params


def _runtime_modules(format_class=JSONSchemaFormat, inkling_has_function=True):
    names = (
        "vllm",
        "vllm.parser",
        "vllm.parser.abstract_parser",
        "vllm.parser.inkling",
        "xgrammar",
        "xgrammar.structural_tag",
    )
    modules = {name: types.ModuleType(name) for name in names}
    for name, module in modules.items():
        parent, _, child = name.rpartition(".")
        if parent:
            setattr(modules[parent], child, module)
    modules["xgrammar.structural_tag"].JSONSchemaFormat = format_class
    users = ["vllm.parser.abstract_parser"]
    if inkling_has_function:
        users.append("vllm.parser.inkling")
    for name in users:
        modules[name].structured_outputs_to_format = _structured_outputs_to_format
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
        "naim_vllm_entrypoint": ("_install_fp8_scale_hook",),
    }
    replaced = dict(modules)
    for name, functions in other_hooks.items():
        replaced[name] = types.ModuleType(name)
        for function in functions:
            setattr(replaced[name], function, mock.Mock(return_value=False))
    log = io.StringIO()
    with (
        mock.patch.dict(sys.modules, replaced),
        mock.patch.dict(os.environ, {"NAIM_VLLM_FP8_SCALE_POLICY": "required"}),
        contextlib.redirect_stderr(log),
    ):
        runpy.run_path(str(HOOK_ROOT / "sitecustomize.py"))
    replaced["naim_vllm_entrypoint"]._install_fp8_scale_hook.assert_called_once_with()
    return log.getvalue()


class InklingJsonWhitespaceTests(unittest.TestCase):
    def test_limit_applies_only_to_the_inkling_parser(self):
        modules = _runtime_modules()
        with mock.patch.dict(sys.modules, modules):
            self.assertTrue(hook.install_inkling_json_whitespace_limit())
            self.assertFalse(hook.install_inkling_json_whitespace_limit())

        convert = modules["vllm.parser.inkling"].structured_outputs_to_format
        self.assertEqual(convert(JSONSchemaFormat()).max_whitespace_cnt, 32)
        self.assertIs(
            modules["vllm.parser.abstract_parser"].structured_outputs_to_format,
            _structured_outputs_to_format,
        )

    def test_other_formats_and_a_configured_limit_do_not_change(self):
        modules = _runtime_modules()
        with mock.patch.dict(sys.modules, modules):
            hook.install_inkling_json_whitespace_limit()

        convert = modules["vllm.parser.inkling"].structured_outputs_to_format
        self.assertEqual(convert(JSONSchemaFormat(4)).max_whitespace_cnt, 4)
        self.assertIsNone(convert(RegexFormat()).max_whitespace_cnt)
        self.assertIsNone(convert(None))

    def test_xgrammar_without_the_field_keeps_the_original_function(self):
        modules = _runtime_modules(format_class=FormatWithoutLimit)
        with mock.patch.dict(sys.modules, modules):
            with self.assertRaisesRegex(RuntimeError, "max_whitespace_cnt"):
                hook.install_inkling_json_whitespace_limit()
        self.assertIs(
            modules["vllm.parser.inkling"].structured_outputs_to_format,
            _structured_outputs_to_format,
        )

    def test_sitecustomize_installs_the_limit(self):
        modules = _runtime_modules()
        log = _run_sitecustomize(modules)
        self.assertIn("installed Inkling 2 JSON whitespace limit: 32", log)
        convert = modules["vllm.parser.inkling"].structured_outputs_to_format
        self.assertEqual(convert(JSONSchemaFormat()).max_whitespace_cnt, 32)

    def test_sitecustomize_continues_and_logs_a_missing_limit(self):
        unsupported = {
            # vLLM 0.26 has an Inkling parser without this function.
            "function": _runtime_modules(inkling_has_function=False),
            "field": _runtime_modules(format_class=FormatWithoutLimit),
            # None in sys.modules makes the import fail.
            "parser": _runtime_modules() | {"vllm.parser": None},
            "xgrammar": _runtime_modules() | {"xgrammar.structural_tag": None},
        }
        for missing, modules in unsupported.items():
            with self.subTest(missing=missing):
                log = _run_sitecustomize(modules)
                self.assertIn(
                    "warning: Inkling 2 JSON whitespace limit is not installed", log
                )
                self.assertNotIn("installed Inkling 2 JSON", log)


if __name__ == "__main__":
    unittest.main()

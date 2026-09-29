#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import json
import pathlib
import sys
import tempfile
from unittest import mock


ROOT = pathlib.Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "maglev-service-profile.py"
SPEC = importlib.util.spec_from_file_location("maglev_service_profile", SCRIPT)
assert SPEC and SPEC.loader
MODULE = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MODULE
SPEC.loader.exec_module(MODULE)


def inventory(node_name: str = "gpu01-bcc9", storage_root: str = "/var/lib/naim/storage", disk_gib: int = 300):
    return {
        "node_name": node_name,
        "storage_root": storage_root,
        "free_disk_bytes": disk_gib * 1024**3,
        "total_disk_bytes": disk_gib * 1024**3,
        "gpus": [{
            "index": "0",
            "name": "NVIDIA GB10",
            "total_mib": 128 * 1024,
            "free_mib": 100 * 1024,
            "compute_capability": "12.1",
            "memory_source": "host_physical",
        }],
    }


def expect_error(payload: dict, text: str, **options) -> None:
    try:
        MODULE.render_profile(template(), payload, True, **options)
    except MODULE.ProfileError as error:
        assert text in str(error), error
        return
    raise AssertionError("expected ProfileError")


def template() -> dict:
    return json.loads((ROOT / "config" / "v2-maglev-service-gpu01" / "desired-state.v2.json").read_text())


def main() -> None:
    source = template()
    rendered = MODULE.render_profile(source, inventory(), True)
    assert rendered == source
    assert rendered["model"]["served_model_name"] == MODULE.MODEL_REPO
    assert rendered["runtime"]["engine"] == "llama.cpp"
    assert rendered["runtime"]["llama_ctx_size"] == 32768
    assert rendered["webgateway"]["image"].startswith("registry.example.org/naim/webgateway-runtime@sha256:")

    without_voice = MODULE.render_profile(source, inventory(), False)
    assert without_voice["model"] == source["model"]
    assert without_voice["features"]["voice_listener"]["enabled"] is False
    assert without_voice["features"]["voice_maker"]["enabled"] is False
    assert without_voice["resources"]["voice_module"]["gpu_enabled"] is False
    assert without_voice["resources"]["voice_maker"]["gpu_enabled"] is False
    assert source["features"]["voice_listener"]["enabled"] is True

    expect_error(inventory(node_name="other-node"), "configured GPU01 node")
    expect_error(inventory(storage_root="/other/storage"), "storage root")
    expect_error(inventory(disk_gib=100), "160 GiB")
    expect_error(inventory(), "configured GPU device", preferred_gpu_devices=("1",))
    expect_error(inventory(), "local model", model_library_node="other-node")
    missing_gpu = inventory()
    missing_gpu["gpus"][0]["index"] = "1"
    expect_error(missing_gpu, "configured GPU device")

    with tempfile.TemporaryDirectory() as directory:
        storage_root = pathlib.Path(directory)
        nvidia_result = mock.Mock(stdout="0, NVIDIA Unified Test GPU, [N/A], [N/A], 12.1\n")
        with mock.patch.object(MODULE.shutil, "which", return_value="/usr/bin/nvidia-smi"), \
             mock.patch.object(MODULE.subprocess, "run", return_value=nvidia_result), \
             mock.patch.object(MODULE, "host_memory_mib", return_value=(512, 256)):
            detected = MODULE.collect_local_inventory("gpu01-bcc9", storage_root)
        assert detected["gpus"][0]["memory_source"] == "host_physical"
        assert detected["host_available_memory_mib"] == 256

    print("maglev-service profile tests passed")


if __name__ == "__main__":
    main()

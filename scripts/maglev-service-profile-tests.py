#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import json
import pathlib
from unittest import mock
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]
SCRIPT = ROOT / "scripts" / "maglev-service-profile.py"
SPEC = importlib.util.spec_from_file_location("maglev_service_profile", SCRIPT)
assert SPEC and SPEC.loader
MODULE = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MODULE
SPEC.loader.exec_module(MODULE)


def inventory(gpus, disk_gib=300, free_disk_gib=None):
    return {
        "node_name": "test-node",
        "storage_root": "/srv/naim/storage",
        "free_disk_bytes": (free_disk_gib if free_disk_gib is not None else disk_gib) * 1024**3,
        "total_disk_bytes": disk_gib * 1024**3,
        "gpus": gpus,
    }


def gpu(index, total, free=None, name="NVIDIA Test GPU", compute="10.0", memory_source="gpu"):
    return {
        "index": str(index),
        "name": name,
        "total_mib": total * 1024,
        "free_mib": (free if free is not None else total) * 1024,
        "compute_capability": compute,
        "memory_source": memory_source,
    }


def template():
    return json.loads(
        (ROOT / "config" / "v2-maglev-service-gpu01" / "desired-state.v2.json").read_text()
    )


def expect_error(payload, text, voice=True):
    try:
        MODULE.render_profile(template(), payload, voice)
    except MODULE.ProfileError as error:
        assert text in str(error), error
        return
    raise AssertionError("expected ProfileError")


def main():
    single = MODULE.render_profile(
        template(),
        inventory([gpu(0, 128)]),
        True,
    )
    assert single["runtime"]["tensor_parallel_size"] == 1
    assert single["runtime"]["workers"] == 1
    assert len(single["worker"]["assignments"]) == 1
    assert single["runtime"]["max_model_len"] == 32768
    assert single["runtime"]["max_num_seqs"] == 4
    assert single["runtime"]["quantization"] == "auto"
    assert single["runtime"]["tool_call_parser"] == "qwen3_coder"
    assert single["runtime"]["enable_auto_tool_choice"] is True
    assert single["runtime"]["kv_cache_dtype"] == "auto"
    assert single["runtime"]["attention_backend"] == "TRITON_ATTN"
    assert single["runtime"]["speculative_config"] == {
        "method": "mtp",
        "num_speculative_tokens": 1,
    }
    assert single["features"]["turboquant"]["enabled"] is False
    assert single["model"]["source"]["ref"] == MODULE.MODEL_REPO
    assert single["model"]["served_model_name"] == MODULE.MODEL_REPO
    assert single["model"]["source"]["path"] == (
        "/srv/naim/storage/model-directory/"
        "orcarouter/Qwen3.8-27B-Uncensored-FP8"
    )
    assert single["features"]["maglev_service"]["model_family"] == "qwen3.8-uncensored"
    assert single["features"]["maglev_service"]["modalities"] == "text"
    assert single["features"]["maglev_service"]["vision_available"] is False
    assert single["features"]["voice_maker"]["enabled"] is True
    voice_maker = single["features"]["voice_maker"]
    assert voice_maker["codec_chunk_ramp"][-1] == voice_maker["codec_chunk_frames"]
    assert voice_maker["initial_codec_chunk_frames"] == voice_maker["codec_chunk_ramp"][0]
    assert single["features"]["voice_listener"]["model"]["source"]["path"].startswith(
        "/srv/naim/storage/"
    )
    assert single["features"]["voice_maker"]["model"]["source"]["path"] == (
        "/srv/naim/storage/tts/Qwen/Qwen3-TTS-12Hz-1.7B-Base"
    )
    assert "revision" not in single["model"]["source"]
    assert single["resources"]["voice_module"]["gpu_fraction"] == 0.062
    assert single["resources"]["voice_maker"]["gpu_fraction"] == 0.188

    remote = MODULE.render_profile(
        template(),
        inventory([gpu(0, 128), gpu(1, 128)]),
        True,
        model_library_node="storage-node",
        model_library_root=pathlib.Path("/srv/model-library"),
        preferred_gpu_devices=("1",),
    )
    assert remote["model"]["materialization"]["mode"] == "prepare_on_worker"
    assert remote["model"]["materialization"]["source_node_name"] == "storage-node"
    assert remote["model"]["source"]["path"].startswith("/srv/model-library/")
    assert remote["features"]["voice_listener"]["model"]["source"]["node"] == "storage-node"
    assert remote["features"]["voice_maker"]["model"]["source"]["node"] == "storage-node"
    assert remote["worker"]["assignments"] == [{"node": "test-node", "gpu_device": "1"}]

    dual = MODULE.render_profile(
        template(),
        inventory([gpu(0, 96), gpu(1, 96)]),
        True,
    )
    assert dual["runtime"]["tensor_parallel_size"] == 1
    assert dual["runtime"]["workers"] == 1
    assert len(dual["worker"]["assignments"]) == 1
    assert dual["worker"]["assignments"][0]["gpu_device"] in {"0", "1"}

    text_only = MODULE.render_profile(
        template(),
        inventory([gpu(0, 64)]),
        False,
    )
    assert text_only["features"]["voice_listener"]["enabled"] is False
    assert text_only["runtime"]["tensor_parallel_size"] == 1
    assert text_only["runtime"]["workers"] == 1

    four = MODULE.render_profile(
        template(),
        inventory([gpu(index, 40) for index in range(4)]),
        False,
    )
    assert four["runtime"]["tensor_parallel_size"] == 4

    expect_error(inventory([gpu(0, 48)]), "do not fit", voice=True)
    expect_error(inventory([gpu(0, 128)], disk_gib=100), "160 GiB")
    low_free_upgrade = MODULE.render_profile(
        template(), inventory([gpu(0, 128)], disk_gib=300, free_disk_gib=40), True
    )
    assert low_free_upgrade["resources"]["shared_disk_gb"] == MODULE.MIN_DISK_GIB
    unified = inventory(
        [gpu(0, 128, memory_source="host_physical")],
    )
    unified["host_available_memory_mib"] = 70 * 1024
    unified_profile = MODULE.render_profile(template(), unified, True)
    assert unified_profile["resources"]["worker"]["memory_cap_mb"] == 48 * 1024
    assert unified_profile["runtime"]["gpu_memory_utilization"] == 0.375
    expect_error(
        inventory([gpu(0, 48, name="A"), gpu(1, 48, name="B")]),
        "do not fit",
        voice=False,
    )
    try:
        MODULE.render_profile(
            template(), inventory([gpu(0, 128)]), False, preferred_gpu_devices=("9",)
        )
    except MODULE.ProfileError as error:
        assert "unavailable" in str(error)
    else:
        raise AssertionError("expected unavailable GPU error")

    with tempfile.TemporaryDirectory() as directory:
        output = pathlib.Path(directory) / "state.json"
        output.write_text(json.dumps(single))
        assert json.loads(output.read_text())["plane_name"] == "maglev-service"

    with tempfile.TemporaryDirectory() as directory:
        storage_root = pathlib.Path(directory)
        nvidia_result = mock.Mock(
            stdout="0, NVIDIA Unified Test GPU, [N/A], [N/A], 12.1\n"
        )
        with mock.patch.object(MODULE.shutil, "which", return_value="/usr/bin/nvidia-smi"), \
             mock.patch.object(MODULE.subprocess, "run", return_value=nvidia_result), \
             mock.patch.object(MODULE, "host_memory_mib", return_value=(512, 256)):
            detected = MODULE.collect_local_inventory("test-node", storage_root)
        assert detected["gpus"] == [
            {
                "index": "0",
                "name": "NVIDIA Unified Test GPU",
                "total_mib": 512,
                "free_mib": 512,
                "compute_capability": "12.1",
                "memory_source": "host_physical",
            }
        ]
        assert detected["host_available_memory_mib"] == 256

    print("maglev-service profile tests passed")


if __name__ == "__main__":
    main()

#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import json
import pathlib
import subprocess
import sys
import tempfile
import types


ROOT = pathlib.Path(__file__).resolve().parents[1]
INSTALLER = ROOT / "scripts" / "maglev-service-install.py"
SPEC = importlib.util.spec_from_file_location("maglev_service_install", INSTALLER)
assert SPEC and SPEC.loader
MODULE = importlib.util.module_from_spec(SPEC)
sys.modules[SPEC.name] = MODULE
SPEC.loader.exec_module(MODULE)


def main() -> None:
    accounts = json.loads(
        (ROOT / "config" / "maglev-service-installation-accounts.json").read_text(
            encoding="utf-8"
        )
    )
    assert [item["name"] for item in accounts] == [
        "maglev-local-deployer",
        "maglev-owner-runtime",
    ]
    assert accounts[1]["plane_name"] == "maglev-service"
    assert accounts[1]["scopes"] == ["knowledge:write", "plane:access"]
    assert MODULE.plane_is_converged(
        {
            "planes": [
                {
                    "name": "maglev-service",
                    "state": "running",
                    "generation": 7,
                    "applied_generation": 7,
                    "staged_update": False,
                }
            ]
        }
    )
    assert not MODULE.plane_is_converged(
        {
            "planes": [
                {
                    "name": "maglev-service",
                    "state": "running",
                    "generation": 8,
                    "applied_generation": 7,
                    "staged_update": True,
                }
            ]
        }
    )
    expected_state = {
        "model": {
            "served_model_name": "example/new-model",
            "materialization": {"local_path": "/models/example/new-model"},
        }
    }
    assert MODULE.interaction_is_ready_for_state(
        {
            "ready": True,
            "active_model_id": "example/new-model",
            "runtime_status": {
                "active_model_id": "example/new-model",
                "cached_local_model_path": "/models/example/new-model",
                "inference_ready": True,
                "gateway_ready": True,
            },
        },
        expected_state,
    )
    assert not MODULE.interaction_is_ready_for_state(
        {
            "ready": True,
            "active_model_id": "example/new-model",
            "runtime_status": {
                "active_model_id": "example/old-model",
                "cached_local_model_path": "/models/example/old-model",
                "inference_ready": True,
                "gateway_ready": True,
            },
        },
        expected_state,
    )
    assert not MODULE.interaction_is_ready_for_state(
        {"ready": True, "runtime_status": {}}, {}
    )

    with tempfile.TemporaryDirectory() as directory:
        root = pathlib.Path(directory)
        state_root = root / "state-must-not-exist"
        storage_root = root / "storage-must-not-exist"
        inventory = root / "inventory.json"
        inventory.write_text(
            json.dumps(
                {
                    "node_name": "test-node",
                    "storage_root": str(storage_root),
                    "free_disk_bytes": 300 * 1024**3,
                    "gpus": [
                        {
                            "index": "0",
                            "name": "NVIDIA Test GPU",
                            "total_mib": 128 * 1024,
                            "free_mib": 128 * 1024,
                            "compute_capability": "10.0",
                        }
                    ],
                }
            ),
            encoding="utf-8",
        )
        result = subprocess.run(
            [
                "python3",
                str(INSTALLER),
                "plan",
                "--inventory-json",
                str(inventory),
                "--state-root",
                str(state_root),
                "--storage-root",
                str(storage_root),
            ],
            check=True,
            capture_output=True,
            text=True,
        )
        plan = json.loads(result.stdout)
        assert plan["phase"] == "plan"
        assert plan["runtime"]["tensor_parallel_size"] == 1
        assert plan["runtime"]["max_num_seqs"] == 4
        assert plan["runtime"]["quantization"] == "auto"
        assert plan["runtime"]["tool_call_parser"] == "qwen3_coder"
        assert plan["runtime"]["enable_auto_tool_choice"] is True
        assert plan["voice_enabled"] is True
        assert not state_root.exists(), "plan must not create installer state"
        assert not storage_root.exists(), "plan must not create storage"

        invalid_root = subprocess.run(
            ["python3", str(INSTALLER), "plan", "--state-root", "/"],
            capture_output=True,
            text=True,
        )
        assert invalid_root.returncode != 0
        assert "must not be /" in invalid_root.stderr

        insecure_remote = subprocess.run(
            [
                "python3",
                str(INSTALLER),
                "status",
                "--controller-url",
                "http://controller.example",
                "--state-root",
                str(root / "state"),
            ],
            capture_output=True,
            text=True,
        )
        assert insecure_remote.returncode != 0
        assert "remote controller must use HTTPS" in insecure_remote.stderr

        assert MODULE.DEFAULT_MODEL_REVISION == "0787858da83e6640e289c0c22d092d92f4e97fdb"
        assert MODULE.model_library_node_is_writable(
            {
                "nodes": [
                    {
                        "node_name": "worker-node",
                        "derived_role": "worker",
                        "storage_role_enabled": False,
                    }
                ]
            },
            "worker-node",
        )
        assert not MODULE.model_library_node_is_writable(
            {"nodes": [{"node_name": "worker-node", "derived_role": "unknown"}]},
            "worker-node",
        )
        source_upgrade = types.SimpleNamespace(
            distribution="source",
            controller_url="http://127.0.0.1:18080",
            operation="upgrade",
        )
        assert MODULE.should_refresh_local_stack(source_upgrade, True)
        source_upgrade.operation = "install"
        assert not MODULE.should_refresh_local_stack(source_upgrade, True)
        assert MODULE.should_refresh_local_stack(source_upgrade, False)
        source_upgrade.controller_url = "https://controller.example"
        assert not MODULE.should_refresh_local_stack(source_upgrade, False)

        class FakeController:
            def __init__(self) -> None:
                self.requests = []

            def request(self, method, path, body=None, timeout=90):
                self.requests.append((method, path, body, timeout))
                if method == "POST":
                    return {"job": {"id": "qwen-job"}}
                if path == "/api/v1/model-library":
                    return {
                        "items": [],
                        "nodes": [
                            {
                                "node_name": "storage-node",
                                "storage_root": "/srv/model-library",
                            }
                        ],
                    }
                return {"jobs": [{"id": "qwen-job", "status": "completed"}]}

        controller = FakeController()
        model_args = types.SimpleNamespace(
            storage_root=storage_root,
            without_voice=True,
            model_revision=MODULE.DEFAULT_MODEL_REVISION,
            node="test-node",
            model_timeout=1,
            model_library_node="storage-node",
            model_library_root=None,
            voice_maker_revision=MODULE.DEFAULT_VOICE_MAKER_REVISION,
        )
        MODULE.ensure_models(controller, model_args)
        assert model_args.model_library_root == pathlib.Path("/srv/model-library")
        download = next(item for item in controller.requests if item[0] == "POST")
        assert download[1] == "/api/v1/model-library/download"
        assert download[2] == {
            "model_id": "orcarouter/Qwen3.8-27B-Uncensored-FP8",
            "source_type": "huggingface_repo",
            "source_repo": "orcarouter/Qwen3.8-27B-Uncensored-FP8",
            "source_revision": "0787858da83e6640e289c0c22d092d92f4e97fdb",
            "target_node_name": "storage-node",
            "target_subdir": (
                "model-directory/orcarouter/"
                "Qwen3.8-27B-Uncensored-FP8"
            ),
            "format": "model-directory",
        }

        existing_controller = FakeController()
        model_path = (
            "/srv/model-library/model-directory/orcarouter/"
            "Qwen3.8-27B-Uncensored-FP8"
        )
        existing = {
            "items": [
                {
                    "node_name": "storage-node",
                    "path": model_path,
                    "paths": [model_path],
                    "format": "model-directory",
                },
                {
                    "node_name": "storage-node",
                    "path": "/srv/model-library/tts/Qwen/Qwen3-TTS-12Hz-1.7B-Base/config.json",
                    "paths": [
                        "/srv/model-library/tts/Qwen/Qwen3-TTS-12Hz-1.7B-Base/config.json",
                        "/srv/model-library/tts/Qwen/Qwen3-TTS-12Hz-1.7B-Base/model.safetensors",
                    ],
                    "format": "tts/qwen3-tts",
                },
                {
                    "node_name": "storage-node",
                    "path": (
                        "/srv/model-library/whisper.cpp/ggerganov/large-v3-turbo-q5_0/"
                        "ggml-large-v3-turbo-q5_0.bin"
                    ),
                    "paths": [
                        "/srv/model-library/whisper.cpp/ggerganov/large-v3-turbo-q5_0/"
                        "ggml-large-v3-turbo-q5_0.bin"
                    ],
                    "format": "whisper.cpp",
                },
            ],
            "nodes": [
                {"node_name": "storage-node", "storage_root": "/srv/model-library"}
            ],
        }
        model_args.without_voice = False
        MODULE.ensure_models(existing_controller, model_args, existing)
        assert not any(item[0] == "POST" for item in existing_controller.requests)

    print("maglev-service installer tests passed")


if __name__ == "__main__":
    main()

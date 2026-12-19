#!/usr/bin/env python3

from __future__ import annotations

import importlib.util
import json
import pathlib
import subprocess
import sys
import tempfile
import types
from unittest import mock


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
        storage_root = pathlib.Path("/var/lib/naim/storage")
        inventory = root / "inventory.json"
        inventory.write_text(
            json.dumps(
                {
                    "node_name": "gpu01-bcc9",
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
        assert plan["runtime"]["engine"] == "llama.cpp"
        assert plan["runtime"]["llama_ctx_size"] == 32768
        assert plan["voice_enabled"] is True
        assert not state_root.exists(), "plan must not create installer state"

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

        assert MODULE.DEFAULT_MODEL_REVISION == ""
        assert MODULE.model_library_node_is_writable(
            {
                "nodes": [
                    {
                        "node_name": "worker-node",
                        "derived_role": "compute",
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
        local_model_root = root / "model-directory" / "orcarouter" / "Qwen3.8-Flash-Next-Uncensored-GGUF"
        local_model_root.mkdir(parents=True)
        (local_model_root / "model.gguf").write_bytes(b"GGUF")
        model_args = types.SimpleNamespace(
            storage_root=root,
            without_voice=True,
            model_revision=MODULE.DEFAULT_MODEL_REVISION,
            node="gpu01-bcc9",
            model_timeout=1,
            model_library_node="gpu01-bcc9",
            model_library_root=root,
            voice_maker_revision=MODULE.DEFAULT_VOICE_MAKER_REVISION,
        )
        local_template = json.loads((ROOT / "config" / "v2-maglev-service-gpu01" / "desired-state.v2.json").read_text())
        local_template["model"]["source"]["path"] = str(local_model_root)
        with mock.patch.object(MODULE, "load_json", return_value=local_template):
            MODULE.ensure_models(controller, model_args, {"items": []})
            assert not any(item[0] == "POST" for item in controller.requests)
            (local_model_root / "model.gguf").unlink()
            try:
                MODULE.ensure_models(controller, model_args, {"items": []})
            except MODULE.InstallError as error:
                assert "local Flash Next GGUF model is missing" in str(error)
            else:
                raise AssertionError("missing GGUF must fail")

    print("maglev-service installer tests passed")


if __name__ == "__main__":
    main()

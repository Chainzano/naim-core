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
    assert accounts[1]["scopes"] == ["plane:access"]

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
        assert plan["runtime"]["tool_call_parser"] == "qwen3_xml"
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

        assert MODULE.DEFAULT_MODEL_REVISION == "8d96896c2067d0aa67a9c4cd7014626290c4c6b7"

        class FakeController:
            def __init__(self) -> None:
                self.requests = []

            def request(self, method, path, body=None, timeout=90):
                self.requests.append((method, path, body, timeout))
                if method == "POST":
                    return {"job": {"id": "qwen-job"}}
                return {"jobs": [{"id": "qwen-job", "status": "completed"}]}

        controller = FakeController()
        model_args = types.SimpleNamespace(
            storage_root=storage_root,
            without_voice=True,
            model_revision=MODULE.DEFAULT_MODEL_REVISION,
            node="test-node",
            model_timeout=1,
        )
        MODULE.ensure_models(controller, model_args)
        download = next(item for item in controller.requests if item[0] == "POST")
        assert download[1] == "/api/v1/model-library/download"
        assert download[2] == {
            "model_id": "protoLabsAI/Qwen3.6-35B-A3B-uncensored-heretic-FP8",
            "source_type": "huggingface_repo",
            "source_repo": "protoLabsAI/Qwen3.6-35B-A3B-uncensored-heretic-FP8",
            "source_revision": "8d96896c2067d0aa67a9c4cd7014626290c4c6b7",
            "target_node_name": "test-node",
            "target_subdir": (
                "model-directory/protoLabsAI/"
                "Qwen3.6-35B-A3B-uncensored-heretic-FP8"
            ),
            "format": "model-directory",
        }

    print("maglev-service installer tests passed")


if __name__ == "__main__":
    main()

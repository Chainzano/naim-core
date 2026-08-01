#!/usr/bin/env python3

from __future__ import annotations

import json
import pathlib
import subprocess
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]
INSTALLER = ROOT / "scripts" / "maglev-service-install.py"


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

    print("maglev-service installer tests passed")


if __name__ == "__main__":
    main()

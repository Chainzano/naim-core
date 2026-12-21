"""Check the readiness that inferctl displays and saves after a status merge."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile


def write_json(path, value):
    path.write_text(json.dumps(value), encoding="utf-8")


def check_readiness(inferctl, root):
    status_path = root / "runtime-status.json"
    config_path = root / "config.json"
    profiles_path = root / "profiles.json"
    first_replica = {"name": "worker-a", "replica_index": 0, "replica_leader": True}
    second_replica = {"name": "worker-b", "replica_index": 1, "replica_leader": True}
    write_json(config_path, {
        "plane": {"name": "test-infer"},
        "control": {"root": str(root), "controller_url": "http://127.0.0.1:18080"},
        "inference": {
            "runtime_engine": "vllm",
            "distributed_backend": "ray",
            "primary_infer_node": "test-node",
            "net_if": "lo",
            "models_root": str(root),
            "gguf_cache_dir": str(root),
            "infer_log_dir": str(root),
            "llama_port": 18081,
        },
        "gateway": {"listen_host": "127.0.0.1", "listen_port": 18082,
                    "server_name": "test-infer"},
        "gpu_nodes": [],
        "worker_group": {"expected_workers": 1,
                         "members": [first_replica, second_replica]},
    })
    write_json(profiles_path, {"profiles": {}})
    write_json(root / "active-model.json", {"model_id": "test-model"})
    worker_group = root / "worker-group"
    worker_group.mkdir()

    def mark_worker_ready(replica):
        write_json(worker_group / (replica["name"] + ".json"), {
            **replica,
            "instance_name": replica["name"],
            "active_model_id": "test-model",
            "base_url": "http://127.0.0.1:18083",
            "ready": True,
        })

    mark_worker_ready(first_replica)
    write_json(status_path, {
        "runtime_phase": "running",
        "runtime_backend": "vllm",
        "inference_ready": True,
        "gateway_ready": True,
        "ready": True,
        "launch_ready": True,
    })
    command = [inferctl, "status", "--config", str(config_path),
               "--profiles", str(profiles_path), "--apply"]
    for expected in [False, True]:
        result = subprocess.run(command, check=True, capture_output=True,
                                text=True, timeout=15)
        assert f"launch_ready={'yes' if expected else 'no'}" in result.stdout, result.stdout
        saved = json.loads(status_path.read_text(encoding="utf-8"))
        assert saved["inference_ready"] is True and saved["gateway_ready"] is True, saved
        assert saved["replica_groups_expected"] == 2, saved
        assert saved["replica_groups_ready"] == (2 if expected else 1), saved
        assert saved["launch_ready"] is expected and saved["ready"] is expected, saved
        if not expected:
            mark_worker_ready(second_replica)

    # A stopped supervisor cannot carry ready probes into a new status file.
    saved["runtime_phase"] = "stopped"
    write_json(status_path, saved)
    result = subprocess.run(command, check=True, capture_output=True,
                            text=True, timeout=15)
    assert "launch_ready=no" in result.stdout, result.stdout
    saved = json.loads(status_path.read_text(encoding="utf-8"))
    assert saved["runtime_phase"] == "stopped", saved
    assert saved["inference_ready"] is False and saved["gateway_ready"] is False, saved
    assert saved["launch_ready"] is False and saved["ready"] is False, saved


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="naim-replica-readiness-") as directory:
        check_readiness(sys.argv[1], Path(directory))

"""Exercise the real pre-model container boot writes without starting a model."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory(prefix="naim-model-boot-") as directory:
    root = Path(directory)
    control = root / "private-control"
    control.mkdir()
    data = root / "private-data"
    config = {
        "instance": {"name": "infer-synthetic"}, "plane": {"name": "synthetic"},
        "control": {"root": str(control), "controller_url": "http://127.0.0.1:1"},
        "inference": {
            "primary_infer_node": "synthetic", "runtime_engine": "llama.cpp", "distributed_backend": "local",
            "net_if": "lo", "models_root": str(data / "artifacts"), "model_cache_dir": str(data / "cache"),
            "gguf_cache_dir": str(data / "gguf"), "infer_log_dir": str(data / "logs"), "llama_port": 8000,
            "llama_ctx_size": 32768, "llama_threads": 3, "llama_gpu_layers": 0,
        },
        "gpu_nodes": [], "gateway": {"listen_host": "127.0.0.1", "listen_port": 18080, "server_name": "_"},
    }
    active = {"plane_name": "synthetic", "model_id": "synthetic-selected-model",
              "runtime_model_path": "/models/synthetic-selected.gguf", "llama_args": ["--reasoning", "off"]}
    (control / "active-model.json").write_text(json.dumps(active))
    config_path = root / "infer-runtime.json"
    config_bytes = json.dumps(config).encode()
    config_path.write_bytes(config_bytes)
    profiles = root / "profiles.json"
    profiles.write_text(json.dumps({"profiles": {"synthetic": {"llama_args": ["--ctx-size", "32768"]}}}))
    env = {"PATH": "/usr/bin:/bin", "HOME": str(data), "HF_HUB_OFFLINE": "1",
           "HF_HUB_DISABLE_TELEMETRY": "1", "DO_NOT_TRACK": "1"}
    for command in ("prepare-runtime", "prepare-runtime", "bootstrap-runtime"):
        result = subprocess.run([binary, command, "--config", str(config_path), "--profiles", str(profiles),
                                 "--profile", "synthetic", "--apply"],
                                env=env, capture_output=True, timeout=5)
        assert result.returncode == 0, (command, result.stderr.decode(errors="replace"))
    for name in ("models_root", "model_cache_dir", "gguf_cache_dir", "infer_log_dir"):
        assert Path(config["inference"][name]).is_dir(), name
    assets = json.loads((control / "runtime-assets.json").read_text())
    assert assets["plane_name"] == "synthetic" and assets["runtime_profile"] == "synthetic"
    assert json.loads((control / "active-model.json").read_text()) == active
    assert config_path.read_bytes() == config_bytes
    print(json.dumps({"passed": True, "processUid": os.getuid(), "models": 0,
                      "controlWrite": True, "cacheWrite": True, "selectedModelUnchanged": True}))

"""Exercise pre-model boot writes and llama-server arguments without starting a model."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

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
    bundled = Path(__file__).resolve().parents[1] / "runtime/infer/runtime-profiles.json"
    listing = [binary, "list-profiles", "--profiles", str(bundled)]
    count = len(json.loads(bundled.read_text())["profiles"])
    standalone = subprocess.check_output(listing, env=env, text=True, timeout=5)
    assert standalone.count("ctx_size_per_slot=from-plane") == count
    assert "--ctx-size" not in standalone and "--jinja" in standalone
    for engine, maximum, expected in (("llama.cpp", 8192, 32768), ("llama.cpp", 65536, 65536),
                                      ("vllm", 8192, 8192)):
        settings = dict(config["inference"], runtime_engine=engine, max_model_len=maximum,
                        max_num_seqs=4)
        sample = root / "context.json"
        sample.write_text(json.dumps({"inference": settings}))
        output = subprocess.check_output(listing + ["--config", str(sample)], env=env,
                                         text=True, timeout=5)
        assert output.count(f"ctx_size_per_slot={expected}\n") == count, output
    implicit_env = dict(env, NAIM_INFER_RUNTIME_CONFIG=str(config_path))
    output = subprocess.check_output(listing, env=implicit_env, text=True, timeout=5)
    assert output.count("ctx_size_per_slot=32768\n") == count
    sample.write_text(json.dumps(dict(config, inference=dict(config["inference"], max_model_len=65536))))
    plan = subprocess.check_output([binary, "plan-launch", "--config", str(sample),
                                    "--profiles", str(profiles)], env=env, text=True, timeout=5)
    assert "ctx_size_per_slot:65536 " in plan, plan
    for command in ("prepare-runtime", "prepare-runtime", "bootstrap-runtime"):
        result = subprocess.run([binary, command, "--config", str(config_path), "--profiles", str(profiles),
                                 "--profile", "synthetic", "--apply"],
                                env=env, capture_output=True, timeout=5)
        assert result.returncode == 0, (command, result.stderr.decode(errors="replace"))
    assert "ctx_size_per_slot=32768" in result.stdout.decode()
    assert "--ctx-size" not in result.stdout.decode()
    for name in ("models_root", "model_cache_dir", "gguf_cache_dir", "infer_log_dir"):
        assert Path(config["inference"][name]).is_dir(), name
    assets = json.loads((control / "runtime-assets.json").read_text())
    assert assets["llama_args"] == []
    assert assets["plane_name"] == "synthetic" and assets["runtime_profile"] == "synthetic"
    assert json.loads((control / "active-model.json").read_text()) == active
    assert config_path.read_bytes() == config_bytes
    model = root / "synthetic.gguf"
    model.touch()
    fake_server = root / "llama-server"
    fake_server.write_text(
        '#!/bin/sh\nprintf "%s\\n" "$@" > "$NAIM_TEST_SERVER_ARGV"\n'
        ': > "$NAIM_TEST_SERVER_DONE"\n'
    )
    fake_server.chmod(0o700)
    argv_path = root / "server-argv.txt"
    done_path = root / "server-argv.done"
    launch_env = dict(env, PATH=str(root), NAIM_LLAMA_SERVER_BIN=str(fake_server),
                      NAIM_TEST_SERVER_ARGV=str(argv_path), NAIM_TEST_SERVER_DONE=str(done_path))
    (control / "active-model.json").write_text(json.dumps(dict(
        active, runtime_model_path=str(model),
        llama_args=["--moe-cache-fit", "--reasoning", "off"],
    )))
    # Stop inferctl after the fake server records its arguments.
    for flavor, threads, expected in (
        ("default", None, None), ("default", 0, None),
        ("default", 3, 3), ("default", 8, 8),
        ("turboquant", None, 8), ("turboquant", 3, 3),
    ):
        settings = dict(config["inference"], runtime_flavor=flavor,
                        llama_port=0)
        if threads is None:
            del settings["llama_threads"]
        else:
            settings["llama_threads"] = threads
        sample.write_text(json.dumps(dict(config, inference=settings)))
        done_path.unlink(missing_ok=True)
        command = [binary, "launch-runtime", "--config", str(sample),
                   "--profiles", str(profiles), "--backend", "llama-server"]
        with subprocess.Popen(command, env=launch_env, stdout=subprocess.DEVNULL,
                              stderr=subprocess.PIPE, text=True) as process:
            try:
                deadline = time.monotonic() + 5
                while not done_path.exists() and process.poll() is None and time.monotonic() < deadline:
                    time.sleep(0.025)
                process.terminate()
                _, stderr = process.communicate(timeout=5)
            finally:
                if process.poll() is None:
                    process.kill()
        assert process.returncode == 1 and done_path.exists(), stderr
        argv = argv_path.read_text().splitlines()
        expected_fit_count = 0 if flavor == "turboquant" else 1
        assert argv.count("--moe-cache-fit") == expected_fit_count, argv
        assert argv[argv.index("--reasoning") + 1] == "off", argv
        if expected is None:
            assert "--threads" not in argv, argv
        else:
            assert argv.count("--threads") == 1, argv
            assert argv[argv.index("--threads") + 1] == str(expected), argv
    print(json.dumps({"passed": True, "processUid": os.getuid(), "models": 0,
                      "controlWrite": True, "cacheWrite": True,
                      "selectedModelUnchanged": True, "launchArgsChecked": True}))

#!/usr/bin/env python3
import importlib.util
import json
import os
import signal
import subprocess
import sys
import tempfile
import time
import urllib.request
from pathlib import Path


ENGINE = os.environ.get("NAIM_VOICE_MAKER_ENGINE", "qwen3-tts-vllm-omni").strip().lower()
QWEN_ENGINES = {"qwen3-tts", "qwen3-tts-vllm-omni", "qwen3_tts_vllm_omni"}
SERVER = "/runtime/voice-maker/server.py"
MODEL_EDGE = "/runtime/voice-maker/model_gateway.py"


def _apply_runtime_limits(config, environ=None):
    environ = os.environ if environ is None else environ
    stages = config.get("stages", [])
    if not isinstance(stages, list) or not stages:
        raise ValueError("Qwen3-TTS deploy config must define at least one stage")

    total_gpu_fraction = float(
        environ.get("QWEN3_TTS_TOTAL_GPU_MEMORY_UTILIZATION", "0.18")
    )
    if not 0.0 < total_gpu_fraction <= 1.0:
        raise ValueError(
            "QWEN3_TTS_TOTAL_GPU_MEMORY_UTILIZATION must be in the range (0, 1]"
        )
    max_num_seqs = int(environ.get("QWEN3_TTS_MAX_NUM_SEQS", "4"))
    if max_num_seqs < 1:
        raise ValueError("QWEN3_TTS_MAX_NUM_SEQS must be at least 1")
    active_stream_window = int(
        environ.get("QWEN3_TTS_ACTIVE_STREAM_WINDOW", "2")
    )
    if active_stream_window < 1:
        raise ValueError("QWEN3_TTS_ACTIVE_STREAM_WINDOW must be at least 1")

    raw_stage_kv_limits = environ.get(
        "QWEN3_TTS_STAGE_KV_CACHE_MEMORY_MB", "{}"
    ).strip()
    try:
        stage_kv_limits = json.loads(raw_stage_kv_limits or "{}")
    except json.JSONDecodeError as error:
        raise ValueError(
            "QWEN3_TTS_STAGE_KV_CACHE_MEMORY_MB must be a JSON object"
        ) from error
    if not isinstance(stage_kv_limits, dict):
        raise ValueError("QWEN3_TTS_STAGE_KV_CACHE_MEMORY_MB must be a JSON object")
    if "0" not in stage_kv_limits:
        active_stage_sequences = min(active_stream_window, max_num_seqs)
        stage_kv_limits["0"] = max(1024, 256 + 512 * active_stage_sequences)

    raw_stage_batch_limits = environ.get(
        "QWEN3_TTS_STAGE_MAX_NUM_BATCHED_TOKENS", '{"0": 512}'
    ).strip()
    try:
        stage_batch_limits = json.loads(raw_stage_batch_limits or "{}")
    except json.JSONDecodeError as error:
        raise ValueError(
            "QWEN3_TTS_STAGE_MAX_NUM_BATCHED_TOKENS must be a JSON object"
        ) from error
    if not isinstance(stage_batch_limits, dict):
        raise ValueError(
            "QWEN3_TTS_STAGE_MAX_NUM_BATCHED_TOKENS must be a JSON object"
        )

    stage_gpu_fraction = total_gpu_fraction / len(stages)
    for index, stage in enumerate(stages):
        if not isinstance(stage, dict):
            raise ValueError("each Qwen3-TTS stage must be an object")
        stage["gpu_memory_utilization"] = stage_gpu_fraction
        stage["max_num_seqs"] = max_num_seqs
        stage_id = str(stage.get("stage_id", index))
        if stage_id in stage_batch_limits:
            batch_limit = stage_batch_limits[stage_id]
            if (
                not isinstance(batch_limit, int)
                or isinstance(batch_limit, bool)
                or batch_limit < 1
            ):
                raise ValueError(
                    "Qwen3-TTS stage batch token limits must be positive integers"
                )
            max_model_len = stage.get("max_model_len")
            if isinstance(max_model_len, int) and batch_limit > max_num_seqs * max_model_len:
                raise ValueError(
                    "Qwen3-TTS stage batch token limit must not exceed "
                    "max_num_seqs * max_model_len"
                )
            stage["max_num_batched_tokens"] = batch_limit
        if stage_id in stage_kv_limits:
            limit_mb = stage_kv_limits[stage_id]
            if not isinstance(limit_mb, int) or isinstance(limit_mb, bool):
                raise ValueError("Qwen3-TTS stage KV cache limits must be integers")
            if not 256 <= limit_mb <= 65536:
                raise ValueError(
                    "Qwen3-TTS stage KV cache limits must be in the range [256, 65536] MiB"
                )
            stage["kv_cache_memory_bytes"] = limit_mb * 1024 * 1024
    return config


def _apply_streaming_tuning(config, environ=None):
    environ = os.environ if environ is None else environ
    chunk_frames = int(environ.get("QWEN3_TTS_CODEC_CHUNK_FRAMES", "8"))
    initial_frames = int(
        environ.get("QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES", "1")
    )
    left_context_frames = int(
        environ.get("QWEN3_TTS_CODEC_LEFT_CONTEXT_FRAMES", "72")
    )
    raw_chunk_ramp = environ.get(
        "QWEN3_TTS_CODEC_CHUNK_RAMP", "[1, 2, 4, 8]"
    ).strip()
    try:
        chunk_ramp = json.loads(raw_chunk_ramp or "[]")
    except json.JSONDecodeError as error:
        raise ValueError("QWEN3_TTS_CODEC_CHUNK_RAMP must be a JSON array") from error
    if not isinstance(chunk_ramp, list):
        raise ValueError("QWEN3_TTS_CODEC_CHUNK_RAMP must be a JSON array")
    for frames in chunk_ramp:
        if (
            not isinstance(frames, int)
            or isinstance(frames, bool)
            or not 1 <= frames <= chunk_frames
        ):
            raise ValueError(
                "QWEN3_TTS_CODEC_CHUNK_RAMP values must be positive integers not greater than QWEN3_TTS_CODEC_CHUNK_FRAMES"
            )
    if not 1 <= chunk_frames <= 100:
        raise ValueError("QWEN3_TTS_CODEC_CHUNK_FRAMES must be in the range [1, 100]")
    if not 1 <= initial_frames <= chunk_frames:
        raise ValueError(
            "QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES must be in the range "
            "[1, QWEN3_TTS_CODEC_CHUNK_FRAMES]"
        )
    if chunk_ramp and chunk_ramp[0] < initial_frames:
        raise ValueError(
            "QWEN3_TTS_CODEC_CHUNK_RAMP first entry must not be smaller than "
            "QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES because the ramp controls the first emitted chunk"
        )
    if chunk_ramp and chunk_ramp[-1] != chunk_frames:
        raise ValueError(
            "QWEN3_TTS_CODEC_CHUNK_RAMP last entry must equal QWEN3_TTS_CODEC_CHUNK_FRAMES"
        )
    if not 1 <= left_context_frames <= 4096:
        raise ValueError(
            "QWEN3_TTS_CODEC_LEFT_CONTEXT_FRAMES must be in the range [1, 4096]"
        )
    connectors = config.get("connectors")
    if not isinstance(connectors, dict):
        raise ValueError("Qwen3-TTS deploy config must define connectors")
    connector = connectors.get("connector_of_shared_memory")
    if not isinstance(connector, dict):
        raise ValueError(
            "Qwen3-TTS deploy config must define connector_of_shared_memory"
        )
    extra = connector.get("extra")
    if not isinstance(extra, dict):
        raise ValueError(
            "Qwen3-TTS shared-memory connector must define an extra object"
        )
    extra["codec_streaming"] = True
    extra["codec_chunk_frames"] = chunk_frames
    extra["initial_codec_chunk_frames"] = initial_frames
    if chunk_ramp:
        extra["codec_chunk_ramp"] = chunk_ramp
    else:
        extra.pop("codec_chunk_ramp", None)
    extra["codec_left_context_frames"] = left_context_frames
    extra["decode_cudagraph_capture_sizes"] = sorted(
        {
            chunk_frames,
            left_context_frames + initial_frames,
            *(left_context_frames + frames for frames in chunk_ramp),
            left_context_frames + chunk_frames,
            2 * left_context_frames + chunk_frames,
        }
    )
    config["async_chunk"] = True
    return config


def _wait_until_ready(url, process, timeout_seconds):
    deadline = time.monotonic() + timeout_seconds
    last_error = "backend did not answer"
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError("vLLM-Omni stopped with exit code " + str(process.returncode))
        try:
            with urllib.request.urlopen(url, timeout=2) as response:
                if 200 <= response.status < 300:
                    return
        except Exception as error:
            last_error = str(error)
        time.sleep(1)
    raise RuntimeError("timed out waiting for vLLM-Omni: " + last_error)


def _deploy_config(output):
    import yaml

    package = importlib.util.find_spec("vllm_omni")
    if package is None or not package.submodule_search_locations:
        raise RuntimeError("vllm_omni package is not installed")
    package_root = Path(next(iter(package.submodule_search_locations))).resolve()
    source = package_root / "deploy" / "qwen3_tts.yaml"
    if not source.is_file():
        raise RuntimeError("Qwen3-TTS deploy config is missing: " + str(source))
    config = yaml.safe_load(source.read_text(encoding="utf-8"))
    custom_voice_dir = os.environ.get("QWEN3_TTS_CUSTOM_VOICE_DIR", "").strip()
    if custom_voice_dir:
        Path(custom_voice_dir).mkdir(parents=True, exist_ok=True)
        config["custom_voice_dir"] = custom_voice_dir
    speaker_samples_dir = os.environ.get("SPEAKER_SAMPLES_DIR", "").strip()
    if speaker_samples_dir:
        Path(speaker_samples_dir).mkdir(parents=True, exist_ok=True)
    _apply_streaming_tuning(config)
    _apply_runtime_limits(config)
    with os.fdopen(os.open(output, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600),
                   "w", encoding="utf-8") as file:
        file.write(yaml.safe_dump(config, sort_keys=False))
    return output


def _run_services():
    with tempfile.TemporaryDirectory(prefix="naim-voice-maker-") as directory:
        return _run_services_in_directory(Path(directory))


def _run_services_in_directory(directory):
    backend = None
    if ENGINE in QWEN_ENGINES:
        model_path = os.environ.get("QWEN3_TTS_MODEL_PATH", "/models/qwen3-tts")
        backend_host = os.environ.get("QWEN3_TTS_BACKEND_HOST", "127.0.0.1")
        if backend_host not in ("127.0.0.1", "localhost"):
            raise ValueError("The Voice Maker backend must use loopback")
        backend_port = int(os.environ.get("QWEN3_TTS_BACKEND_PORT", "18151"))
        os.environ["QWEN3_TTS_BACKEND_URL"] = "http://" + backend_host + ":" + str(backend_port)
        command = [
            "vllm",
            "serve",
            model_path,
            "--omni",
            "--host",
            backend_host,
            "--port",
            str(backend_port),
            "--deploy-config",
            str(_deploy_config(directory / "deploy.yaml")),
        ]
        backend_environment = os.environ.copy()
        backend_environment.pop("NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE", None)
        backend = subprocess.Popen(command, env=backend_environment)
    public_port = 18152
    internal_port = 18153
    server = None
    gateway = None

    def stop(_signum=None, _frame=None):
        if gateway is not None and gateway.poll() is None:
            gateway.terminate()
        if server is not None and server.poll() is None:
            server.terminate()
        if backend is not None and backend.poll() is None:
            backend.terminate()

    signal.signal(signal.SIGTERM, stop)
    signal.signal(signal.SIGINT, stop)
    try:
        if backend is not None:
            _wait_until_ready(
                os.environ["QWEN3_TTS_BACKEND_URL"] + "/health",
                backend,
                int(os.environ.get("QWEN3_TTS_STARTUP_TIMEOUT", "900")),
            )
        server_environment = os.environ.copy()
        server_environment["PORT"] = str(internal_port)
        server_environment["HOST"] = "127.0.0.1"
        server_environment.pop("NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE", None)
        server = subprocess.Popen([sys.executable, SERVER], env=server_environment)
        gateway_environment = os.environ.copy()
        gateway_environment["PORT"] = str(public_port)
        gateway_environment["NAIM_VOICE_MAKER_INTERNAL_URL"] = (
            "http://127.0.0.1:" + str(internal_port)
        )
        gateway_environment["HOST"] = "0.0.0.0"
        gateway = subprocess.Popen([sys.executable, MODEL_EDGE], env=gateway_environment)
        while True:
            if gateway.poll() is not None:
                return gateway.returncode
            if server.poll() is not None:
                gateway.terminate()
                return server.returncode
            if backend is not None and backend.poll() is not None:
                gateway.terminate()
                server.terminate()
                return backend.returncode
            time.sleep(0.5)
    finally:
        stop()
        for process in (gateway, server, backend):
            if process is None:
                continue
            try:
                process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                process.kill()


def main():
    # Only the planner-derived model service runs this program. It has no key
    # mount and must not import the public authentication process.
    if "NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE" in os.environ:
        raise ValueError("The model service must not receive a Voice Maker key path")
    if ENGINE in QWEN_ENGINES and importlib.util.find_spec("vllm_omni") is None:
        raise RuntimeError(
            "The configured Qwen3-TTS engine requires vLLM-Omni, which this "
            "image does not contain. Install its dependencies or explicitly "
            "select an available engine and its model."
        )
    return _run_services()


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception as error:
        print(json.dumps({"event": "voice_maker.start.failed", "error": str(error)}), flush=True)
        raise

#!/usr/bin/env python3
import io
import json
import math
import os
import re
import shutil
import subprocess
import threading
import time
import urllib.error
import urllib.parse
import urllib.request
import wave
from collections import deque
from importlib import metadata
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


HOST = os.environ.get("HOST", "0.0.0.0")
PORT = int(os.environ.get("PORT", os.environ.get("NAIM_VOICE_MAKER_PORT", "18150")))
ENGINE = os.environ.get("NAIM_VOICE_MAKER_ENGINE", "qwen3-tts-vllm-omni").strip().lower()
QWEN_ENGINE_NAMES = {"qwen3-tts", "qwen3-tts-vllm-omni", "qwen3_tts_vllm_omni"}
QWEN_ENGINE = ENGINE in QWEN_ENGINE_NAMES
MODEL_PATH = os.environ.get(
    "QWEN3_TTS_MODEL_PATH" if QWEN_ENGINE else "OMNIVOICE_MODEL_PATH",
    "/models/qwen3-tts" if QWEN_ENGINE else "/models/omnivoice",
)
BACKEND_URL = os.environ.get("QWEN3_TTS_BACKEND_URL", "http://127.0.0.1:18151").rstrip("/")
DEFAULT_VOICE_PROFILE = os.environ.get("QWEN3_TTS_VOICE_PROFILE", "female-bright-v2").strip()
SUPPORTED_LANGUAGES = tuple(
    item.strip().lower()
    for item in os.environ.get("QWEN3_TTS_SUPPORTED_LANGUAGES", "ru,en,de").split(",")
    if item.strip()
)
QWEN_SAMPLE_RATE = int(os.environ.get("QWEN3_TTS_SAMPLE_RATE", "24000"))
DEFAULT_LANGUAGE = os.environ.get(
    "NAIM_VOICE_MAKER_LANGUAGE", os.environ.get("OMNIVOICE_LANGUAGE", "auto")
)
DEFAULT_VOICE_MODE = os.environ.get("OMNIVOICE_VOICE_MODE", "design")
DEFAULT_INSTRUCT = os.environ.get("OMNIVOICE_INSTRUCT", "female, moderate pitch")
DEFAULT_FORMAT = os.environ.get("OMNIVOICE_OUTPUT_FORMAT", "pcm_s16le")
DEFAULT_NUM_STEP = int(os.environ.get("OMNIVOICE_NUM_STEP", "8"))
DEFAULT_POSITION_TEMPERATURE = float(os.environ.get("OMNIVOICE_POSITION_TEMPERATURE", "0.0"))
DEFAULT_CLASS_TEMPERATURE = float(os.environ.get("OMNIVOICE_CLASS_TEMPERATURE", "0.0"))
DEFAULT_NORMALIZE_TEXT = os.environ.get("OMNIVOICE_NORMALIZE_TEXT", "1") != "0"
REQUIRED_DEVICE = os.environ.get("NAIM_VOICE_MAKER_REQUIRED_DEVICE", "gpu").lower()
TORCH_DTYPE = os.environ.get("NAIM_VOICE_MAKER_TORCH_DTYPE", "auto").lower()
FAKE_MODE = os.environ.get("NAIM_VOICE_MAKER_FAKE", "0") == "1"
PREWARM = os.environ.get("NAIM_VOICE_MAKER_PREWARM", "1") != "0"
PREWARM_PROFILE = os.environ.get(
    "NAIM_VOICE_MAKER_PREWARM_PROFILE", "representative"
).strip().lower()
if PREWARM_PROFILE not in ("short", "representative"):
    raise ValueError("NAIM_VOICE_MAKER_PREWARM_PROFILE must be short or representative")
ACTIVE_SYNTHESIS_LIMIT = int(os.environ.get("QWEN3_TTS_ACTIVE_STREAM_WINDOW", "2"))
MAX_SYNTHESIS_REQUESTS = int(os.environ.get("QWEN3_TTS_MAX_NUM_SEQS", "4"))
if ACTIVE_SYNTHESIS_LIMIT < 1 or MAX_SYNTHESIS_REQUESTS < ACTIVE_SYNTHESIS_LIMIT:
    raise ValueError(
        "Qwen3-TTS request capacity must be at least the active synthesis limit"
    )
STATUS_PATH = os.environ.get(
    "NAIM_VOICE_MAKER_RUNTIME_STATUS_PATH",
    "/tmp/naim-voice-maker-runtime-status.json",
)
MAX_JSON_REQUEST_BYTES = int(os.environ.get("NAIM_VOICE_MAKER_MAX_JSON_BYTES", str(1024 * 1024)))
MAX_PROFILE_UPLOAD_BYTES = int(
    os.environ.get("NAIM_VOICE_MAKER_MAX_PROFILE_UPLOAD_BYTES", str(12 * 1024 * 1024))
)

_model = None
_model_error = None
_model_device = None
_model_dtype = None
_model_dtype_override = None
_model_lock = threading.RLock()
_generation_lock = threading.Lock()
_warmup_lock = threading.Lock()
_warmup_state = "disabled" if not PREWARM else "pending"
_warmup_duration_ms = None
_warmup_error = None
_warmup_steps = []
_backend_ready = False
_missing_voice_profiles = []
_uploaded_voice_names = set()
_uploaded_voice_names_updated_at = 0.0
_uploaded_voice_names_lock = threading.Lock()
_request_slots = threading.BoundedSemaphore(MAX_SYNTHESIS_REQUESTS)
_active_slots = threading.BoundedSemaphore(ACTIVE_SYNTHESIS_LIMIT)
_metrics_lock = threading.Lock()
_runtime_metrics = {
    "requests_total": 0,
    "requests_failed": 0,
    "requests_rejected": 0,
    "active": 0,
    "queued": 0,
}
_recent_syntheses = deque(maxlen=256)
_runtime_versions_cache = None


def _engine_name():
    return "qwen3-tts-vllm-omni" if QWEN_ENGINE else "omnivoice"


def _package_version(name):
    try:
        return metadata.version(name)
    except metadata.PackageNotFoundError:
        return None


def _runtime_versions():
    global _runtime_versions_cache
    if _runtime_versions_cache is not None:
        return dict(_runtime_versions_cache)
    torch_version = _package_version("torch")
    result = {
        "vllm": _package_version("vllm"),
        "vllm_omni": _package_version("vllm-omni"),
        "torch": torch_version,
        "torchaudio": _package_version("torchaudio"),
        "torchvision": _package_version("torchvision"),
    }
    cuda_match = re.search(r"\+cu(\d{2,3})", torch_version or "")
    if cuda_match:
        digits = cuda_match.group(1)
        result["torch_cuda"] = digits[:-1] + "." + digits[-1]
    else:
        result["torch_cuda"] = os.environ.get("NAIM_VOICE_MAKER_CUDA_VERSION") or None
    _runtime_versions_cache = dict(result)
    return result


def _percentile(values, fraction):
    if not values:
        return None
    ordered = sorted(values)
    index = min(len(ordered) - 1, max(0, math.ceil(len(ordered) * fraction) - 1))
    return round(ordered[index], 3)


def _runtime_metrics_snapshot():
    with _metrics_lock:
        recent = list(_recent_syntheses)
        result = dict(_runtime_metrics)
    result["capacity"] = MAX_SYNTHESIS_REQUESTS
    result["active_limit"] = ACTIVE_SYNTHESIS_LIMIT
    result["sample_count"] = len(recent)
    for key in ("queue_wait_ms", "first_pcm_ms", "rtf", "max_chunk_gap_ms"):
        values = [entry[key] for entry in recent if entry.get(key) is not None]
        result[key] = {
            "p50": _percentile(values, 0.50),
            "p95": _percentile(values, 0.95),
        }
    return result


def _record_synthesis_metric(metric):
    with _metrics_lock:
        _runtime_metrics["requests_total"] += 1
        if metric.get("status") == "error":
            _runtime_metrics["requests_failed"] += 1
        _recent_syntheses.append(metric)


def _language_code(value):
    code = str(value or "").strip().lower().replace("_", "-").split("-", 1)[0]
    if code in ("", "auto"):
        raise ValueError("voice synthesis requires an explicit language: ru, en, or de")
    if QWEN_ENGINE and code not in SUPPORTED_LANGUAGES:
        raise ValueError(
            "unsupported Qwen3-TTS language: " + code + "; expected " + ", ".join(SUPPORTED_LANGUAGES)
        )
    return code


def _qwen_language_name(code):
    return {"ru": "Russian", "en": "English", "de": "German"}.get(code, code)


def _voice_profile(payload, language):
    voice = payload.get("voice")
    if isinstance(voice, str) and voice.strip():
        profile = voice.strip()
    elif isinstance(voice, dict):
        profile = str(voice.get("profile") or voice.get("name") or "").strip()
    else:
        profile = str(payload.get("voice_profile") or payload.get("voiceProfile") or "").strip()
    profile = profile or DEFAULT_VOICE_PROFILE
    if not profile:
        raise ValueError("Qwen3-TTS requires a named voice profile")
    if profile != DEFAULT_VOICE_PROFILE and _is_uploaded_voice(profile):
        return profile
    for supported_language in SUPPORTED_LANGUAGES:
        if profile.lower().endswith("-" + supported_language):
            profile = profile[: -(len(supported_language) + 1)]
            break
    suffix = "-" + language
    return profile + suffix


def _cache_uploaded_voices(payload):
    global _uploaded_voice_names, _uploaded_voice_names_updated_at
    uploaded = payload.get("uploaded_voices", []) if isinstance(payload, dict) else []
    names = {
        str(item.get("name", "")).strip()
        for item in uploaded
        if isinstance(item, dict) and str(item.get("name", "")).strip()
    }
    with _uploaded_voice_names_lock:
        _uploaded_voice_names = names
        _uploaded_voice_names_updated_at = time.monotonic()


def _remember_uploaded_voice(response_body):
    global _uploaded_voice_names_updated_at
    try:
        payload = json.loads(response_body.decode("utf-8"))
        name = str(payload.get("voice", {}).get("name", "")).strip()
    except (ValueError, TypeError, AttributeError):
        return
    if name:
        with _uploaded_voice_names_lock:
            _uploaded_voice_names.add(name)
            _uploaded_voice_names_updated_at = time.monotonic()


def _is_uploaded_voice(name):
    if FAKE_MODE:
        with _uploaded_voice_names_lock:
            return name in _uploaded_voice_names
    with _uploaded_voice_names_lock:
        if name in _uploaded_voice_names:
            return True
        stale = time.monotonic() - _uploaded_voice_names_updated_at > 30
    if stale:
        try:
            _list_backend_voices()
        except Exception:
            pass
    with _uploaded_voice_names_lock:
        return name in _uploaded_voice_names


def _backend_request(path, payload=None, timeout=120):
    body = None if payload is None else json.dumps(payload, ensure_ascii=False).encode("utf-8")
    request = urllib.request.Request(
        BACKEND_URL + path,
        data=body,
        headers={"Content-Type": "application/json"} if body is not None else {},
        method="POST" if body is not None else "GET",
    )
    try:
        return urllib.request.urlopen(request, timeout=timeout)
    except urllib.error.HTTPError as error:
        detail = error.read().decode("utf-8", errors="replace").strip()
        raise RuntimeError(
            "Qwen3-TTS backend returned HTTP " + str(error.code) + (": " + detail if detail else "")
        ) from error
    except urllib.error.URLError as error:
        raise RuntimeError("Qwen3-TTS backend is unavailable: " + str(error.reason)) from error


def _backend_raw_request(path, body, content_type, timeout=120):
    request = urllib.request.Request(
        BACKEND_URL + path,
        data=body,
        headers={"Content-Type": content_type},
        method="POST",
    )
    try:
        return urllib.request.urlopen(request, timeout=timeout)
    except urllib.error.HTTPError as error:
        detail = error.read().decode("utf-8", errors="replace").strip()
        raise RuntimeError(
            "Qwen3-TTS backend returned HTTP " + str(error.code) + (": " + detail if detail else "")
        ) from error
    except urllib.error.URLError as error:
        raise RuntimeError("Qwen3-TTS backend is unavailable: " + str(error.reason)) from error


def _list_backend_voices():
    with _backend_request("/v1/audio/voices", timeout=10) as response:
        payload = json.loads(response.read().decode("utf-8") or "{}")
    _cache_uploaded_voices(payload)
    return payload


def _read_backend_chunk(response, size=8192):
    read_available = getattr(response, "read1", None)
    if callable(read_available):
        return read_available(size)
    return response.read(size)


def _expected_voice_profiles():
    return [
        _voice_profile({"voice_profile": DEFAULT_VOICE_PROFILE}, language)
        for language in SUPPORTED_LANGUAGES
    ]


def _missing_qwen_voice_profiles():
    payload = _list_backend_voices()
    available = {
        str(name).strip()
        for name in payload.get("voices", [])
        if str(name).strip()
    }
    return [name for name in _expected_voice_profiles() if name not in available]


def _qwen_payload(payload, text, stream):
    language = _language_code(
        payload.get("language") or payload.get("preferred_language") or DEFAULT_LANGUAGE
    )
    result = {
        "input": text,
        "voice": _voice_profile(payload, language),
        "language": _qwen_language_name(language),
        "task_type": "Base",
        "response_format": "pcm",
        "stream": bool(stream),
    }
    if stream:
        result["stream_format"] = "audio"
    instructions = str(payload.get("instructions") or payload.get("style") or "").strip()
    if instructions:
        result["instructions"] = instructions
    return result


class ClientDisconnectedError(Exception):
    """The response consumer closed its transport before the stream ended."""


def _is_client_disconnect_error(error):
    if isinstance(error, (BrokenPipeError, ConnectionResetError, ConnectionAbortedError)):
        return True
    if isinstance(error, OSError) and error.errno in (32, 54, 103, 104):
        return True
    return isinstance(error, ClientDisconnectedError)


def _model_artifact_present(model_path):
    if not model_path or not os.path.isdir(model_path):
        return False
    for name in os.listdir(model_path):
        if name == "pytorch_model.bin" or name.endswith(".safetensors"):
            return True
    return False


def _readiness_probe(load_model=False):
    global _backend_ready
    ready = False
    detail = ""
    device = _model_device
    if FAKE_MODE:
        if PREWARM and _warmup_state != "ready":
            return False, "Voice Maker prewarm is " + _warmup_state, device
        return True, detail, device
    if not MODEL_PATH or not os.path.exists(MODEL_PATH):
        return False, "Voice Maker model path does not exist: " + MODEL_PATH, device
    if not _model_artifact_present(MODEL_PATH):
        return (
            False,
            "Error no file named model.safetensors, or pytorch_model.bin, found in directory " + MODEL_PATH + ".",
            device,
        )
    if _model_error is not None:
        return False, _model_error, device
    if QWEN_ENGINE:
        try:
            with _backend_request("/health", timeout=3) as response:
                _backend_ready = 200 <= response.status < 300
            if not _backend_ready:
                return False, "Qwen3-TTS backend health check failed", device
            if PREWARM and _warmup_state == "awaiting_profiles":
                return True, _warmup_error or "Voice profiles are not provisioned", device
            if PREWARM and _warmup_state != "ready":
                if _warmup_state == "failed":
                    return False, _warmup_error or "Voice Maker prewarm failed", device
                return False, "Voice Maker prewarm is " + _warmup_state, device
            return True, "", "cuda:0" if REQUIRED_DEVICE in ("cuda", "gpu", "rocm") else REQUIRED_DEVICE
        except Exception as error:
            _backend_ready = False
            return False, str(error), device
    if PREWARM and _warmup_state != "ready":
        if _warmup_state == "failed":
            return False, _warmup_error or "Voice Maker prewarm failed", device
        return False, "Voice Maker prewarm is " + _warmup_state, device
    if load_model:
        try:
            _load_model()
            return True, "", _model_device
        except Exception as error:
            return False, str(error), _model_device
    try:
        device = _probe_required_device()
        ready = True
    except Exception as error:
        detail = str(error)
    return ready, detail, device


def _payload_bool(payload, key, fallback):
    value = payload.get(key, fallback)
    if isinstance(value, bool):
        return value
    if isinstance(value, (int, float)):
        return value != 0
    return str(value).strip().lower() not in ("0", "false", "no", "off")


def _number_to_words(value, language):
    try:
        from num2words import num2words

        code = str(language or "en").strip().lower().replace("_", "-").split("-", 1)[0]
        if code in ("auto", ""):
            code = "en"
        return str(num2words(int(value), lang=code))
    except Exception:
        return str(value)


def _normalize_synthesis_text(text, language):
    normalized = str(text)
    code = str(language or "").strip().lower().replace("_", "-").split("-", 1)[0]
    russian = code == "ru" or (not code or code == "auto") and bool(re.search(r"[А-Яа-яЁё]", normalized))

    def time_value(match):
        hour = _number_to_words(int(match.group(1)), "ru" if russian else code)
        minute = _number_to_words(int(match.group(2)), "ru" if russian else code)
        second = match.group(3)
        if russian:
            result = hour + " часов " + minute + " минут"
            if second is not None:
                result += " " + _number_to_words(int(second), "ru") + " секунд"
            return result
        result = hour + " hours " + minute + " minutes"
        if second is not None:
            result += " " + _number_to_words(int(second), code) + " seconds"
        return result

    normalized = re.sub(r"(?<!\d)([0-2]?\d):([0-5]\d)(?::([0-5]\d))?(?!\d)", time_value, normalized)
    normalized = re.sub(r"(?<=\d)[/_-](?=\d)", " ", normalized)
    normalized = re.sub(
        r"(?<!\w)\d+(?!\w)",
        lambda match: _number_to_words(int(match.group(0)), "ru" if russian else code),
        normalized,
    )
    normalized = normalized.replace("/", " ")
    normalized = re.sub(r"\s+", " ", normalized)
    return normalized.strip()


def _synthesis_text(payload, text):
    if not _payload_bool(payload, "normalize_text", DEFAULT_NORMALIZE_TEXT):
        return text
    language = payload.get("language") or payload.get("preferred_language") or DEFAULT_LANGUAGE
    return _normalize_synthesis_text(text, language)


def _write_status(status, ready, detail=""):
    payload = {
        "status": status,
        "ready": ready,
        "engine": _engine_name(),
        "model_path": MODEL_PATH,
        "required_device": REQUIRED_DEVICE,
        "device": _model_device,
        "dtype": _model_dtype,
        "fake": FAKE_MODE,
        "loaded": _backend_ready if QWEN_ENGINE else _model is not None,
        "prewarm": PREWARM,
        "prewarm_profile": PREWARM_PROFILE,
        "warmed": not PREWARM or _warmup_state == "ready",
        "warmup_state": _warmup_state,
        "warmup_ms": _warmup_duration_ms,
        "warmup_error": _warmup_error,
        "warmup_steps": list(_warmup_steps),
        "missing_voice_profiles": list(_missing_voice_profiles),
        "generation_defaults": {
            "num_step": DEFAULT_NUM_STEP,
            "position_temperature": DEFAULT_POSITION_TEMPERATURE,
            "class_temperature": DEFAULT_CLASS_TEMPERATURE,
            "normalize_text": DEFAULT_NORMALIZE_TEXT,
        },
        "voice_profile": DEFAULT_VOICE_PROFILE if QWEN_ENGINE else None,
        "supported_languages": list(SUPPORTED_LANGUAGES) if QWEN_ENGINE else [],
        "detail": detail,
        "runtime_versions": _runtime_versions(),
        "runtime_metrics": _runtime_metrics_snapshot(),
        "updated_at_ms": int(time.time() * 1000),
    }
    try:
        os.makedirs(os.path.dirname(STATUS_PATH), exist_ok=True)
        with open(STATUS_PATH, "w", encoding="utf-8") as output:
            json.dump(payload, output)
    except OSError:
        pass


def _consume_qwen_warmup_stream(text, language):
    compatibility_payload = {
        "language": language,
        "voice": DEFAULT_VOICE_PROFILE,
        "style": DEFAULT_INSTRUCT,
    }
    backend_payload = _qwen_payload(
        compatibility_payload,
        _synthesis_text(compatibility_payload, text),
        True,
    )
    chunk_count = 0
    audio_bytes = 0
    with _backend_request("/v1/audio/speech", backend_payload) as response:
        while True:
            block = _read_backend_chunk(response)
            if not block:
                break
            chunk_count += 1
            audio_bytes += len(block)
    if chunk_count == 0 or audio_bytes == 0 or audio_bytes % 2 != 0:
        raise RuntimeError("Qwen3-TTS representative prewarm produced invalid PCM")
    return {"chunks": chunk_count, "audio_bytes": audio_bytes}


def _run_prewarm_step(name, text, language):
    started = time.monotonic()
    if QWEN_ENGINE and not FAKE_MODE:
        result = _consume_qwen_warmup_stream(text, language)
    else:
        result = _synthesize(
            {
                "text": text,
                "language": language,
                "format": "pcm_s16le",
                "instruct": DEFAULT_INSTRUCT,
            }
        )
    return {
        "name": name,
        "status": "ok",
        "duration_ms": int((time.monotonic() - started) * 1000),
        **{key: result[key] for key in ("chunks", "audio_bytes") if key in result},
    }


def _run_prewarm():
    global _warmup_state, _warmup_duration_ms, _warmup_error, _missing_voice_profiles
    global _warmup_steps
    if not PREWARM:
        return
    with _warmup_lock:
        if _warmup_state not in ("pending", "failed"):
            return
        _warmup_state = "running"
        _warmup_error = None
        _warmup_steps = []
    started = time.monotonic()
    _write_status("warming", False)
    try:
        if QWEN_ENGINE and not FAKE_MODE:
            _missing_voice_profiles = _missing_qwen_voice_profiles()
            if _missing_voice_profiles:
                detail = "Missing voice profiles: " + ", ".join(_missing_voice_profiles)
                with _warmup_lock:
                    _warmup_state = "awaiting_profiles"
                    _warmup_duration_ms = int((time.monotonic() - started) * 1000)
                    _warmup_error = detail
                _write_status("running", True, detail)
                return
        _warmup_steps.append(_run_prewarm_step("short", "Ready.", "en"))
        if PREWARM_PROFILE == "representative":
            _warmup_steps.append(
                _run_prewarm_step(
                    "medium",
                    "The voice service is ready. It can provide a clear and stable spoken response without changing the selected voice.",
                    "en",
                )
            )
            _warmup_steps.append(
                _run_prewarm_step(
                    "long",
                    "Голосовой сервис завершает полный прогрев. Этот текст проверяет длинный поток, границы звуковых блоков, устойчивость декодера и завершение ответа без потери последних слов.",
                    "ru",
                )
            )
            concurrent_results = []
            concurrent_errors = []

            def run_concurrent(index):
                try:
                    concurrent_results.append(
                        _run_prewarm_step(
                            "concurrent-" + str(index),
                            "Concurrent voice warmup request " + str(index) + ".",
                            "en",
                        )
                    )
                except Exception as error:
                    concurrent_errors.append(str(error))

            workers = [threading.Thread(target=run_concurrent, args=(index,)) for index in (1, 2)]
            for worker in workers:
                worker.start()
            for worker in workers:
                worker.join()
            if concurrent_errors:
                raise RuntimeError("concurrent prewarm failed: " + "; ".join(concurrent_errors))
            _warmup_steps.extend(sorted(concurrent_results, key=lambda item: item["name"]))
        with _warmup_lock:
            _warmup_state = "ready"
            _warmup_duration_ms = int((time.monotonic() - started) * 1000)
            _warmup_error = None
            _missing_voice_profiles = []
        _write_status("running", True)
    except Exception as error:
        with _warmup_lock:
            _warmup_state = "failed"
            _warmup_duration_ms = int((time.monotonic() - started) * 1000)
            _warmup_error = str(error)
        _write_status("failed", False, str(error))


def _start_prewarm():
    if PREWARM:
        threading.Thread(target=_run_prewarm, name="voice-maker-prewarm", daemon=True).start()


def _restart_prewarm_after_profile_upload():
    global _warmup_state
    if not PREWARM:
        return
    with _warmup_lock:
        if _warmup_state == "running":
            return
        _warmup_state = "pending"
    _start_prewarm()


def _json_response(handler, status, payload):
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    handler.send_response(status)
    handler.send_header("Content-Type", "application/json")
    handler.send_header("Content-Length", str(len(body)))
    handler.end_headers()
    handler.wfile.write(body)


def _wav_bytes(samples, sample_rate):
    pcm = _pcm_s16le_bytes(samples)
    output = io.BytesIO()
    with wave.open(output, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(sample_rate)
        wav.writeframes(pcm)
    return output.getvalue()


def _wav_bytes_from_pcm(pcm, sample_rate):
    output = io.BytesIO()
    with wave.open(output, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(sample_rate)
        wav.writeframes(pcm)
    return output.getvalue()


def _sample_proxy(length):
    class Samples:
        def __len__(self):
            return length

    return Samples()


def _pcm_s16le_bytes(samples):
    pcm = bytearray()
    for sample in samples:
        clipped = max(-1.0, min(1.0, float(sample)))
        pcm.extend(int(clipped * 32767.0).to_bytes(2, "little", signed=True))
    return bytes(pcm)


def _audio_bytes_for_format(samples, sample_rate, output_format):
    if output_format == "wav":
        return _wav_bytes(samples, sample_rate)
    if output_format in ("pcm_s16le", "pcm-s16le", "s16le", "raw_pcm"):
        return _pcm_s16le_bytes(samples)
    raise ValueError("unsupported voice output format: " + output_format)


def _normalized_output_format(payload):
    output_format = str(payload.get("format") or DEFAULT_FORMAT).lower()
    if output_format in ("pcm_s16le", "pcm-s16le", "s16le", "raw_pcm"):
        return "pcm_s16le"
    if output_format == "wav":
        return "wav"
    raise ValueError("supported voice output formats are wav and pcm_s16le")


def _fake_audio(text):
    sample_rate = 24000
    duration = min(3.0, max(0.4, len(text) / 45.0))
    count = int(sample_rate * duration)
    freq = 220.0
    return [
        0.15 * math.sin(2.0 * math.pi * freq * index / sample_rate)
        for index in range(count)
    ], sample_rate


_VISEME_TARGETS = {
    "rest": {"mouthWidth": -1.0, "mouthForm": 0.25213677, "mouthOpen": 0.5104166},
    "closed": {"mouthWidth": -0.8, "mouthForm": 0.20, "mouthOpen": 0.05},
    "open": {"mouthWidth": -0.1, "mouthForm": 0.55, "mouthOpen": 0.80},
    "wide": {"mouthWidth": 0.55, "mouthForm": 0.65, "mouthOpen": 0.45},
    "round": {"mouthWidth": -0.55, "mouthForm": 0.25, "mouthOpen": 0.50},
    "teeth": {"mouthWidth": 0.25, "mouthForm": 0.60, "mouthOpen": 0.25},
    "narrow": {"mouthWidth": 0.0, "mouthForm": 0.45, "mouthOpen": 0.30},
}
_MAX_VISEME_CUES = 256


def _viseme_language(payload, text):
    language = str(payload.get("language") or DEFAULT_LANGUAGE or "auto").lower()
    if language.startswith("ru") or re.search(r"[А-Яа-яЁё]", text):
        return "ru"
    if language.startswith("en"):
        return "en"
    return "en"


def _phoneme_text(text, language):
    executable = shutil.which("espeak-ng")
    if executable:
        try:
            result = subprocess.run(
                [executable, "-q", "--ipa=3", "-v", language, "--stdin"],
                check=True,
                capture_output=True,
                input=text,
                text=True,
                timeout=2,
            )
            value = result.stdout.strip()
            if value:
                return value
        except (OSError, subprocess.SubprocessError):
            pass
    return text.lower()


def _viseme_for_symbol(symbol):
    if symbol.isspace() or symbol in ".,!?;:—-…":
        return "rest"
    lowered = symbol.lower()
    if lowered in "pbmпбм":
        return "closed"
    if lowered in "fvфв":
        return "teeth"
    if lowered in "aɑɐæɒʌаыяэ":
        return "open"
    if lowered in "iɪeɛjийеэ":
        return "wide"
    if lowered in "oɔuʊwоую":
        return "round"
    return "narrow"


def _sample_count(samples):
    if hasattr(samples, "numel"):
        return int(samples.numel())
    return len(samples)


def _viseme_timeline(payload, text, samples, sample_rate, offset_ms=0):
    duration_ms = max(1, int(round(_sample_count(samples) * 1000.0 / max(1, sample_rate))))
    phonemes = _phoneme_text(text, _viseme_language(payload, text))
    symbols = [symbol for symbol in phonemes if not symbol.isspace() or symbol == " "]
    if not symbols:
        symbols = [" "]
    weights = []
    for symbol in symbols:
        viseme = _viseme_for_symbol(symbol)
        weights.append(0.45 if viseme == "rest" else (1.7 if viseme in ("open", "wide", "round") else 1.0))
    total_weight = max(0.001, sum(weights))
    cues = []
    cursor = 0.0
    for symbol, weight in zip(symbols, weights):
        start_ms = int(round(cursor * duration_ms / total_weight))
        cursor += weight
        end_ms = int(round(cursor * duration_ms / total_weight))
        viseme = _viseme_for_symbol(symbol)
        if cues and cues[-1]["viseme"] == viseme:
            cues[-1]["durationMs"] = max(1, end_ms - cues[-1]["timeMs"])
            continue
        if cues and start_ms <= cues[-1]["timeMs"]:
            cues[-1]["durationMs"] = max(1, end_ms - cues[-1]["timeMs"])
            continue
        cue = {
            "timeMs": start_ms,
            "durationMs": max(1, end_ms - start_ms),
            "viseme": viseme,
        }
        cue.update(_VISEME_TARGETS[viseme])
        cues.append(cue)
    if len(cues) > _MAX_VISEME_CUES:
        compacted = []
        for index in range(_MAX_VISEME_CUES):
            first_index = index * len(cues) // _MAX_VISEME_CUES
            last_index = max(
                first_index,
                (index + 1) * len(cues) // _MAX_VISEME_CUES - 1,
            )
            cue = dict(cues[first_index])
            end_ms = cues[last_index]["timeMs"] + cues[last_index]["durationMs"]
            cue["durationMs"] = max(1, end_ms - cue["timeMs"])
            compacted.append(cue)
        cues = compacted
    return {
        "schema": "maglev.voice.viseme.v1",
        "offsetMs": int(offset_ms),
        "durationMs": duration_ms,
        "cues": cues,
    }


def _dtype_name(dtype):
    if dtype is None:
        return None
    return str(dtype).replace("torch.", "")


def _torch_dtype(torch, default_dtype):
    requested = _model_dtype_override or TORCH_DTYPE
    if requested in ("", "auto"):
        return default_dtype
    if requested in ("float16", "fp16", "half"):
        return torch.float16
    if requested in ("bfloat16", "bf16"):
        return torch.bfloat16
    if requested in ("float32", "fp32", "full"):
        return torch.float32
    raise RuntimeError(
        "Unsupported NAIM_VOICE_MAKER_TORCH_DTYPE="
        + requested
        + "; expected auto, float16, bfloat16, or float32."
    )


def _select_device(torch):
    if REQUIRED_DEVICE in ("cuda", "gpu", "rocm"):
        if torch.cuda.is_available():
            return "cuda:0", _torch_dtype(torch, torch.float16)
        raise RuntimeError(
            "Voice Maker requires CUDA/ROCm GPU access through torch.cuda; "
            "CPU fallback is disabled."
        )

    if REQUIRED_DEVICE == "vulkan":
        vulkan = getattr(getattr(torch, "backends", None), "vulkan", None)
        if vulkan is not None and vulkan.is_available():
            return "vulkan", _torch_dtype(torch, torch.float32)
        raise RuntimeError(
            "Voice Maker requires a Vulkan-capable Torch backend; "
            "CPU fallback is disabled."
        )

    raise RuntimeError(
        "Unsupported NAIM_VOICE_MAKER_REQUIRED_DEVICE="
        + REQUIRED_DEVICE
        + "; expected cuda, rocm, gpu, or vulkan."
    )


def _probe_required_device():
    if FAKE_MODE:
        return None
    import torch

    device, _ = _select_device(torch)
    return device


def _load_model():
    global _model, _model_error, _model_device, _model_dtype
    if FAKE_MODE:
        return None
    with _model_lock:
        if _model is not None:
            return _model
        if not MODEL_PATH or not os.path.exists(MODEL_PATH):
            _model_error = "OMNIVOICE_MODEL_PATH does not exist: " + MODEL_PATH
            raise RuntimeError(_model_error)
        try:
            import torch
            from omnivoice import OmniVoice

            device, dtype = _select_device(torch)

            _model = OmniVoice.from_pretrained(MODEL_PATH, device_map=device, dtype=dtype)
            _model_device = device
            _model_dtype = _dtype_name(dtype)
            _model_error = None
            return _model
        except Exception as error:
            _model_error = str(error)
            raise


def _clear_loaded_model(error=None):
    global _model, _model_error, _model_device, _model_dtype
    with _model_lock:
        _model = None
        _model_device = None
        _model_dtype = None
        _model_error = str(error) if error is not None else None
    try:
        import torch

        if torch.cuda.is_available():
            torch.cuda.empty_cache()
    except Exception:
        pass


def _looks_like_dtype_mismatch(error):
    message = str(error).lower()
    return "same dtype" in message or (
        "mat1" in message and "mat2" in message and "dtype" in message
    )


def _enable_dtype_fallback(torch):
    global _model_dtype_override
    if _model_dtype_override in ("float32", "fp32", "full"):
        return False
    if TORCH_DTYPE not in ("", "auto", "float16", "fp16", "half", "bfloat16", "bf16"):
        return False
    _model_dtype_override = "float32"
    _clear_loaded_model("retrying with float32 after dtype mismatch")
    return True


def _generation_kwargs(payload, text):
    kwargs = {"text": text}
    voice = payload.get("voice") if isinstance(payload.get("voice"), dict) else {}
    ref_audio = voice.get("reference_audio_path") or payload.get("ref_audio")
    ref_text = voice.get("reference_text") or payload.get("ref_text")
    instruct = voice.get("instruct") or payload.get("instruct") or DEFAULT_INSTRUCT
    if ref_audio:
        kwargs["ref_audio"] = ref_audio
        if ref_text:
            kwargs["ref_text"] = ref_text
    elif DEFAULT_VOICE_MODE == "design" and instruct:
        kwargs["instruct"] = instruct
    for key in (
        "speed",
        "duration",
        "num_step",
        "guidance_scale",
        "t_shift",
        "denoise",
        "postprocess_output",
        "layer_penalty_factor",
        "position_temperature",
        "class_temperature",
        "audio_chunk_duration",
        "audio_chunk_threshold",
        "language",
    ):
        if key in payload:
            kwargs[key] = payload[key]
    kwargs.setdefault("num_step", DEFAULT_NUM_STEP)
    kwargs.setdefault("position_temperature", DEFAULT_POSITION_TEMPERATURE)
    kwargs.setdefault("class_temperature", DEFAULT_CLASS_TEMPERATURE)
    return kwargs


def _generation_config_payload(payload):
    keys = {
        "num_step",
        "guidance_scale",
        "t_shift",
        "denoise",
        "postprocess_output",
        "layer_penalty_factor",
        "position_temperature",
        "class_temperature",
        "audio_chunk_duration",
        "audio_chunk_threshold",
    }
    result = {key: payload[key] for key in keys if key in payload}
    result.setdefault("num_step", DEFAULT_NUM_STEP)
    result.setdefault("position_temperature", DEFAULT_POSITION_TEMPERATURE)
    result.setdefault("class_temperature", DEFAULT_CLASS_TEMPERATURE)
    return result


def _generate_samples(payload, text):
    if FAKE_MODE:
        samples, sample_rate = _fake_audio(text)
        return samples, sample_rate

    model = _load_model()
    kwargs = _generation_kwargs(payload, text)
    with _generation_lock:
        generated = model.generate(**kwargs)
    return generated[0], 24000


def _qwen_synthesize_pcm(payload, text):
    started = time.monotonic()
    request_payload = _qwen_payload(payload, text, False)
    with _backend_request("/v1/audio/speech", request_payload) as response:
        pcm = response.read()
    if not pcm or len(pcm) % 2 != 0:
        raise RuntimeError("Qwen3-TTS backend returned invalid PCM audio")
    return pcm, QWEN_SAMPLE_RATE, int((time.monotonic() - started) * 1000), request_payload["voice"]


def _proxy_openai_speech(handler, payload, queue_wait_ms=0):
    global _model_error
    started = time.monotonic()
    first_pcm_ms = None
    previous_chunk_at = None
    max_chunk_gap_ms = 0.0
    chunk_count = 0
    audio_bytes = 0
    metric_status = "error"
    headers_sent = False
    if not QWEN_ENGINE:
        raise ValueError("OpenAI speech API requires the Qwen3-TTS engine")
    text = str(payload.get("input") or payload.get("text") or "").strip()
    if not text:
        raise ValueError("input is required")
    compatibility_payload = {
        "language": payload.get("language") or payload.get("preferred_language") or DEFAULT_LANGUAGE,
        "voice": payload.get("voice") or DEFAULT_VOICE_PROFILE,
        "style": payload.get("instructions") or payload.get("style") or "",
    }
    backend_payload = _qwen_payload(
        compatibility_payload,
        _synthesis_text(compatibility_payload, text),
        bool(payload.get("stream")),
    )
    response_format = str(payload.get("response_format") or "pcm").strip().lower()
    if response_format not in ("pcm", "wav"):
        raise ValueError("response_format must be pcm or wav")
    backend_payload["response_format"] = response_format
    try:
        with _backend_request("/v1/audio/speech", backend_payload) as response:
            content_type = (
                "audio/pcm; rate=" + str(QWEN_SAMPLE_RATE) + "; channels=1; format=s16le"
            )
            if response_format == "wav":
                content_type = "audio/wav"
            if not payload.get("stream"):
                audio = response.read()
                if not audio:
                    raise RuntimeError("Qwen3-TTS backend produced no audio")
                audio_bytes = len(audio)
                handler.send_response(200)
                handler.send_header("Content-Type", content_type)
                handler.send_header("Content-Length", str(len(audio)))
                handler.send_header("X-Voice-Engine", _engine_name())
                handler.send_header("X-Voice-Profile", backend_payload["voice"])
                handler.send_header("X-Voice-Queue-Wait-Ms", str(int(queue_wait_ms)))
                handler.end_headers()
                headers_sent = True
                handler.wfile.write(audio)
                _model_error = None
                metric_status = "ok"
                return
            handler.send_response(200)
            handler.send_header("Content-Type", content_type)
            handler.send_header("Cache-Control", "no-store")
            handler.send_header("X-Accel-Buffering", "no")
            handler.send_header("X-Voice-Engine", _engine_name())
            handler.send_header("X-Voice-Profile", backend_payload["voice"])
            handler.send_header("X-Voice-Queue-Wait-Ms", str(int(queue_wait_ms)))
            handler.end_headers()
            headers_sent = True
            handler.close_connection = True
            while True:
                block = _read_backend_chunk(response)
                if not block:
                    break
                received_at = time.monotonic()
                if first_pcm_ms is None:
                    first_pcm_ms = (received_at - started) * 1000
                if previous_chunk_at is not None:
                    max_chunk_gap_ms = max(
                        max_chunk_gap_ms, (received_at - previous_chunk_at) * 1000
                    )
                previous_chunk_at = received_at
                chunk_count += 1
                audio_bytes += len(block)
                handler.wfile.write(block)
                handler.wfile.flush()
            _model_error = None
            metric_status = "ok"
    except Exception as error:
        if _is_client_disconnect_error(error):
            metric_status = "cancelled"
            return
        _model_error = str(error)
        if headers_sent:
            return
        raise
    finally:
        total_ms = (time.monotonic() - started) * 1000
        audio_duration_ms = None
        rtf = None
        if response_format == "pcm" and audio_bytes > 0:
            audio_duration_ms = audio_bytes * 1000 / (QWEN_SAMPLE_RATE * 2)
            if audio_duration_ms > 0:
                rtf = total_ms / audio_duration_ms
        _record_synthesis_metric(
            {
                "status": metric_status,
                "queue_wait_ms": round(queue_wait_ms, 3),
                "first_pcm_ms": None if first_pcm_ms is None else round(first_pcm_ms, 3),
                "total_ms": round(total_ms, 3),
                "audio_duration_ms": None if audio_duration_ms is None else round(audio_duration_ms, 3),
                "rtf": None if rtf is None else round(rtf, 4),
                "max_chunk_gap_ms": round(max_chunk_gap_ms, 3),
                "chunks": chunk_count,
                "audio_bytes": audio_bytes,
            }
        )


def _synthesize(payload):
    global _model_error
    text = str(payload.get("text", "")).strip()
    if not text:
        raise ValueError("text is required")
    output_format = _normalized_output_format(payload)
    synthesis_text = _synthesis_text(payload, text)

    started = time.monotonic()
    if QWEN_ENGINE and not FAKE_MODE:
        try:
            pcm, sample_rate, duration_ms, voice_profile = _qwen_synthesize_pcm(
                payload, synthesis_text
            )
        except ValueError:
            raise
        except Exception as error:
            _model_error = str(error)
            raise
        _model_error = None
        audio = pcm if output_format == "pcm_s16le" else _wav_bytes_from_pcm(pcm, sample_rate)
        return {
            "status": "ok",
            "engine": _engine_name(),
            "voiceProfile": voice_profile,
            "format": output_format,
            "sample_rate": sample_rate,
            "channels": 1,
            "visemeTimeline": _viseme_timeline(
                payload, synthesis_text, _sample_proxy(len(pcm) // 2), sample_rate
            ),
            "metrics": {
                "duration_ms": duration_ms,
                "input_chars": len(text),
                "audio_bytes": len(audio),
            },
        }
    try:
        samples, sample_rate = _generate_samples(payload, synthesis_text)
    except ValueError:
        raise
    except Exception as error:
        if not FAKE_MODE and _looks_like_dtype_mismatch(error):
            import torch

            if _enable_dtype_fallback(torch):
                try:
                    samples, sample_rate = _generate_samples(payload, synthesis_text)
                except Exception as retry_error:
                    _model_error = str(retry_error)
                    raise
            else:
                _model_error = str(error)
                raise
        else:
            _model_error = str(error)
            raise

    _model_error = None
    audio = _audio_bytes_for_format(samples, sample_rate, output_format)
    duration_ms = int((time.monotonic() - started) * 1000)
    return {
        "status": "ok",
        "format": output_format,
        "sample_rate": sample_rate,
        "channels": 1,
        "visemeTimeline": _viseme_timeline(payload, synthesis_text, samples, sample_rate),
        "metrics": {
            "duration_ms": duration_ms,
            "input_chars": len(text),
            "audio_bytes": len(audio),
        },
    }


class Handler(BaseHTTPRequestHandler):
    server_version = "naim-voice-maker/0.1"

    def do_GET(self):
        if self.path.split("?", 1)[0] == "/health":
            ready, detail, device = _readiness_probe(load_model=False)
            _json_response(
                self,
                200 if ready else 503,
                {
                    "status": "ok" if ready else "degraded",
                    "engine": _engine_name(),
                    "model_path": MODEL_PATH,
                    "required_device": REQUIRED_DEVICE,
                    "device": device,
                    "dtype": _model_dtype,
                    "ready": ready,
                    "fake": FAKE_MODE,
                    "loaded": _backend_ready if QWEN_ENGINE else _model is not None,
                    "prewarm": PREWARM,
                    "prewarm_profile": PREWARM_PROFILE,
                    "warmed": not PREWARM or _warmup_state == "ready",
                    "warmup_state": _warmup_state,
                    "warmup_ms": _warmup_duration_ms,
                    "warmup_error": _warmup_error,
                    "warmup_steps": list(_warmup_steps),
                    "missing_voice_profiles": list(_missing_voice_profiles),
                    "runtime_versions": _runtime_versions(),
                    "runtime_metrics": _runtime_metrics_snapshot(),
                    "detail": detail,
                },
            )
            return
        if self.path.split("?", 1)[0] == "/v1/status":
            ready, detail, device = _readiness_probe(load_model=False)
            _json_response(
                self,
                200,
                {
                    "status": "ok" if ready else "degraded",
                    "engine": _engine_name(),
                    "model_path": MODEL_PATH,
                    "required_device": REQUIRED_DEVICE,
                    "device": device,
                    "dtype": _model_dtype,
                    "dtype_policy": TORCH_DTYPE,
                    "ready": ready,
                    "loaded": _backend_ready if QWEN_ENGINE else _model is not None,
                    "prewarm": PREWARM,
                    "prewarm_profile": PREWARM_PROFILE,
                    "warmed": not PREWARM or _warmup_state == "ready",
                    "warmup_state": _warmup_state,
                    "warmup_ms": _warmup_duration_ms,
                    "warmup_error": _warmup_error,
                    "warmup_steps": list(_warmup_steps),
                    "missing_voice_profiles": list(_missing_voice_profiles),
                    "fake": FAKE_MODE,
                    "detail": detail,
                    "error": _model_error or (detail if not ready else None),
                    "language": DEFAULT_LANGUAGE,
                    "voice_mode": DEFAULT_VOICE_MODE,
                    "format": DEFAULT_FORMAT,
                    "voice_profile": DEFAULT_VOICE_PROFILE if QWEN_ENGINE else None,
                    "supported_languages": list(SUPPORTED_LANGUAGES) if QWEN_ENGINE else [],
                    "runtime_versions": _runtime_versions(),
                    "runtime_metrics": _runtime_metrics_snapshot(),
                },
            )
            return
        if self.path.split("?", 1)[0] == "/v1/audio/voices" and QWEN_ENGINE:
            try:
                payload = _list_backend_voices()
                _json_response(self, 200, payload)
            except Exception as error:
                _json_response(self, 503, {"status": "error", "message": str(error)})
            return
        _json_response(self, 404, {"status": "error", "message": "not found"})

    def do_POST(self):
        route = self.path.split("?", 1)[0]
        if route not in ("/v1/audio/speech", "/v1/audio/voices"):
            _json_response(self, 404, {"status": "error", "message": "not found"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            maximum_length = (
                MAX_PROFILE_UPLOAD_BYTES if route == "/v1/audio/voices" else MAX_JSON_REQUEST_BYTES
            )
            if length < 0 or length > maximum_length:
                _json_response(
                    self,
                    413,
                    {"status": "error", "message": "request body is too large"},
                )
                return
            body = self.rfile.read(length)
            if route == "/v1/audio/voices":
                if not QWEN_ENGINE:
                    raise ValueError("voice profile management requires the Qwen3-TTS engine")
                content_type = self.headers.get("Content-Type", "application/octet-stream")
                with _backend_raw_request(route, body, content_type) as response:
                    response_body = response.read()
                    _remember_uploaded_voice(response_body)
                    self.send_response(response.status)
                    self.send_header("Content-Type", response.headers.get("Content-Type", "application/json"))
                    self.send_header("Content-Length", str(len(response_body)))
                    self.end_headers()
                    self.wfile.write(response_body)
                _restart_prewarm_after_profile_upload()
                return
            payload = json.loads(body.decode("utf-8") or "{}")
            if not isinstance(payload, dict):
                raise ValueError("request body must be a JSON object")
            if not _request_slots.acquire(blocking=False):
                with _metrics_lock:
                    _runtime_metrics["requests_rejected"] += 1
                _json_response(
                    self,
                    429,
                    {
                        "status": "error",
                        "message": "Voice Maker request capacity is full",
                        "retryable": True,
                    },
                )
                return
            queued_at = time.monotonic()
            with _metrics_lock:
                _runtime_metrics["queued"] += 1
            active_acquired = False
            try:
                _active_slots.acquire()
                active_acquired = True
                queue_wait_ms = (time.monotonic() - queued_at) * 1000
                with _metrics_lock:
                    _runtime_metrics["queued"] -= 1
                    _runtime_metrics["active"] += 1
                _proxy_openai_speech(self, payload, queue_wait_ms)
            finally:
                if active_acquired:
                    with _metrics_lock:
                        _runtime_metrics["active"] -= 1
                    _active_slots.release()
                else:
                    with _metrics_lock:
                        _runtime_metrics["queued"] -= 1
                _request_slots.release()
        except ValueError as error:
            _json_response(self, 400, {"status": "error", "message": str(error)})
        except Exception as error:
            _write_status("failed", False, str(error))
            _json_response(self, 503, {"status": "error", "message": str(error)})

    def do_DELETE(self):
        prefix = "/v1/audio/voices/"
        route = self.path.split("?", 1)[0]
        if not QWEN_ENGINE or not route.startswith(prefix):
            _json_response(self, 404, {"status": "error", "message": "not found"})
            return
        name = urllib.parse.unquote(route[len(prefix):])
        if not re.fullmatch(r"[A-Za-z0-9._-]{1,64}", name):
            _json_response(self, 400, {"status": "error", "message": "invalid voice name"})
            return
        try:
            request = urllib.request.Request(BACKEND_URL + prefix + name, method="DELETE")
            with urllib.request.urlopen(request, timeout=120) as response:
                body = response.read()
                with _uploaded_voice_names_lock:
                    _uploaded_voice_names.discard(name)
                self.send_response(response.status)
                self.send_header("Content-Type", response.headers.get("Content-Type", "application/json"))
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
        except urllib.error.HTTPError as error:
            body = error.read()
            self.send_response(error.code)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        except Exception as error:
            _json_response(self, 503, {"status": "error", "message": str(error)})

    def log_message(self, fmt, *args):
        print("voice-maker " + fmt % args, flush=True)


if __name__ == "__main__":
    if PREWARM:
        _write_status("starting", False)
        _start_prewarm()
    else:
        ready, detail, _ = _readiness_probe(load_model=False)
        _write_status("running" if ready else "degraded", ready, detail)
    ThreadingHTTPServer((HOST, PORT), Handler).serve_forever()

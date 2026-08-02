#!/usr/bin/env python3
import base64
import io
import json
import math
import os
import re
import shutil
import subprocess
import threading
import time
import wave
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer


HOST = os.environ.get("HOST", "0.0.0.0")
PORT = int(os.environ.get("PORT", os.environ.get("NAIM_VOICE_MAKER_PORT", "18150")))
MODEL_PATH = os.environ.get("OMNIVOICE_MODEL_PATH", "/models/omnivoice")
DEFAULT_LANGUAGE = os.environ.get("OMNIVOICE_LANGUAGE", "auto")
DEFAULT_VOICE_MODE = os.environ.get("OMNIVOICE_VOICE_MODE", "design")
DEFAULT_INSTRUCT = os.environ.get("OMNIVOICE_INSTRUCT", "female, moderate pitch")
DEFAULT_FORMAT = os.environ.get("OMNIVOICE_OUTPUT_FORMAT", "wav")
DEFAULT_STREAM_CHUNK_DURATION = float(os.environ.get("OMNIVOICE_STREAM_CHUNK_DURATION", "3.0"))
DEFAULT_STREAM_CHUNK_THRESHOLD = float(os.environ.get("OMNIVOICE_STREAM_CHUNK_THRESHOLD", "0.0"))
DEFAULT_STREAM_MIN_CHUNK_CHARS = int(os.environ.get("OMNIVOICE_STREAM_MIN_CHUNK_CHARS", "64"))
REQUIRED_DEVICE = os.environ.get("NAIM_VOICE_MAKER_REQUIRED_DEVICE", "gpu").lower()
TORCH_DTYPE = os.environ.get("NAIM_VOICE_MAKER_TORCH_DTYPE", "auto").lower()
FAKE_MODE = os.environ.get("NAIM_VOICE_MAKER_FAKE", "0") == "1"
PREWARM = os.environ.get("NAIM_VOICE_MAKER_PREWARM", "1") != "0"
STATUS_PATH = os.environ.get(
    "NAIM_VOICE_MAKER_RUNTIME_STATUS_PATH",
    "/tmp/naim-voice-maker-runtime-status.json",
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


def _model_artifact_present(model_path):
    if not model_path or not os.path.isdir(model_path):
        return False
    required = ("model.safetensors", "pytorch_model.bin")
    return any(os.path.isfile(os.path.join(model_path, name)) for name in required)


def _readiness_probe(load_model=False):
    ready = False
    detail = ""
    device = _model_device
    if FAKE_MODE:
        if PREWARM and _warmup_state != "ready":
            return False, "Voice Maker prewarm is " + _warmup_state, device
        return True, detail, device
    if not MODEL_PATH or not os.path.exists(MODEL_PATH):
        return False, "OMNIVOICE_MODEL_PATH does not exist: " + MODEL_PATH, device
    if not _model_artifact_present(MODEL_PATH):
        return (
            False,
            "Error no file named model.safetensors, or pytorch_model.bin, found in directory " + MODEL_PATH + ".",
            device,
        )
    if _model_error is not None:
        return False, _model_error, device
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


def _json_line(payload):
    return (json.dumps(payload, ensure_ascii=False) + "\n").encode("utf-8")


def _write_status(status, ready, detail=""):
    payload = {
        "status": status,
        "ready": ready,
        "engine": "omnivoice",
        "model_path": MODEL_PATH,
        "required_device": REQUIRED_DEVICE,
        "device": _model_device,
        "dtype": _model_dtype,
        "fake": FAKE_MODE,
        "loaded": _model is not None,
        "prewarm": PREWARM,
        "warmed": not PREWARM or _warmup_state == "ready",
        "warmup_state": _warmup_state,
        "warmup_ms": _warmup_duration_ms,
        "warmup_error": _warmup_error,
        "detail": detail,
        "updated_at_ms": int(time.time() * 1000),
    }
    try:
        os.makedirs(os.path.dirname(STATUS_PATH), exist_ok=True)
        with open(STATUS_PATH, "w", encoding="utf-8") as output:
            json.dump(payload, output)
    except OSError:
        pass


def _run_prewarm():
    global _warmup_state, _warmup_duration_ms, _warmup_error
    if not PREWARM:
        return
    with _warmup_lock:
        if _warmup_state not in ("pending", "failed"):
            return
        _warmup_state = "running"
        _warmup_error = None
    started = time.monotonic()
    _write_status("warming", False)
    try:
        _synthesize(
            {
                "text": "Ready.",
                "language": "en",
                "format": "pcm_s16le",
                "instruct": DEFAULT_INSTRUCT,
            }
        )
        with _warmup_lock:
            _warmup_state = "ready"
            _warmup_duration_ms = int((time.monotonic() - started) * 1000)
            _warmup_error = None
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


def _audio_payload(audio, sample_rate, output_format):
    payload = {
        "encoding": "base64",
        "format": output_format,
        "sample_rate": sample_rate,
        "sampleRate": sample_rate,
        "channels": 1,
        "content_base64": base64.b64encode(audio).decode("ascii"),
    }
    if output_format == "pcm_s16le":
        payload["content_type"] = "audio/L16; rate=" + str(sample_rate) + "; channels=1"
        payload["pcmEncoding"] = "pcm_s16le"
    else:
        payload["content_type"] = "audio/wav"
    return payload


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


def _text_chunks(text, target_chars=220):
    normalized = " ".join(str(text).split())
    if not normalized:
        return []
    target = max(80, int(target_chars or 220))
    parts = [part.strip() for part in re.split(r"(?<=[.!?。！？])\s+", normalized) if part.strip()]
    if not parts:
        parts = [normalized]
    chunks = []
    current = ""
    for part in parts:
        if not current:
            current = part
            continue
        if len(current) + 1 + len(part) <= target:
            current += " " + part
            continue
        chunks.append(current)
        current = part
    if current:
        chunks.append(current)
    expanded = []
    for chunk in chunks:
        if len(chunk) <= target * 2:
            expanded.append(chunk)
            continue
        words = chunk.split()
        current = ""
        for word in words:
            if current and len(current) + 1 + len(word) > target:
                expanded.append(current)
                current = word
            else:
                current = word if not current else current + " " + word
        if current:
            expanded.append(current)
    return expanded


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
    return kwargs


def _generate_samples(payload, text):
    if FAKE_MODE:
        samples, sample_rate = _fake_audio(text)
        return samples, sample_rate

    model = _load_model()
    kwargs = _generation_kwargs(payload, text)
    with _generation_lock:
        generated = model.generate(**kwargs)
    return generated[0], 24000


def _stream_target_chars(payload, text):
    explicit = payload.get("stream_chunk_chars") or payload.get("streamChunkChars")
    if explicit is not None:
        return max(60, int(explicit))
    if FAKE_MODE:
        return 160
    try:
        model = _load_model()
        kwargs = _generation_kwargs(payload, text)
        speed = float(kwargs.get("speed", 1.0) or 1.0)
        target_tokens = model._estimate_target_tokens(text, kwargs.get("ref_text"), None, speed=speed)
        avg_tokens_per_char = target_tokens / max(1, len(text))
        frame_rate = getattr(model.audio_tokenizer.config, "frame_rate", 50)
        target = int(DEFAULT_STREAM_CHUNK_DURATION * frame_rate / max(0.1, avg_tokens_per_char))
        return max(90, min(360, target))
    except Exception:
        return 220


def _stream_min_chunk_chars(payload):
    explicit = payload.get("stream_min_chunk_chars") or payload.get("streamMinChunkChars")
    if explicit is not None:
        return max(24, int(explicit))
    return max(24, DEFAULT_STREAM_MIN_CHUNK_CHARS)


def _merge_short_text_chunks(chunks, min_chars):
    merged = []
    pending = ""
    for chunk in chunks:
        chunk = " ".join(str(chunk).split())
        if not chunk:
            continue
        pending = (pending + " " + chunk).strip() if pending else chunk
        if len(pending) >= min_chars:
            merged.append(pending)
            pending = ""
    if pending:
        if merged:
            merged[-1] = (merged[-1] + " " + pending).strip()
        else:
            merged.append(pending)
    return merged


def _iter_synthesize_chunks(payload, text):
    if FAKE_MODE:
        chunks = _text_chunks(text, _stream_target_chars(payload, text)) or [text]
        chunks = _merge_short_text_chunks(chunks, _stream_min_chunk_chars(payload))
        for index, chunk in enumerate(chunks):
            started = time.monotonic()
            samples, sample_rate = _fake_audio(chunk)
            yield index, chunk, samples, sample_rate, int((time.monotonic() - started) * 1000)
        return

    model = _load_model()
    from omnivoice import OmniVoiceGenerationConfig
    from omnivoice.models.omnivoice import GenerationTask
    from omnivoice.utils.text import chunk_text_punctuation

    generation_config_keys = {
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
    generation_config_payload = {key: payload[key] for key in generation_config_keys if key in payload}
    generation_config_payload.setdefault("audio_chunk_duration", DEFAULT_STREAM_CHUNK_DURATION)
    generation_config_payload.setdefault("audio_chunk_threshold", DEFAULT_STREAM_CHUNK_THRESHOLD)
    gen_config = OmniVoiceGenerationConfig.from_dict(generation_config_payload)

    kwargs = _generation_kwargs(payload, text)
    language = kwargs.get("language")
    speed = float(kwargs.get("speed", 1.0) or 1.0)
    ref_text = kwargs.get("ref_text")
    ref_audio = kwargs.get("ref_audio")
    instruct = kwargs.get("instruct")
    voice_clone_prompt = None
    if ref_audio:
        voice_clone_prompt = model.create_voice_clone_prompt(
            ref_audio=ref_audio,
            ref_text=ref_text,
            preprocess_prompt=gen_config.preprocess_prompt,
        )

    full_task = model._preprocess_all(
        text=text,
        language=language,
        voice_clone_prompt=voice_clone_prompt,
        instruct=None if voice_clone_prompt is not None else instruct,
        preprocess_prompt=gen_config.preprocess_prompt,
        speed=speed,
    )
    avg_tokens_per_char = full_task.target_lens[0] / max(1, len(text))
    frame_rate = getattr(model.audio_tokenizer.config, "frame_rate", 50)
    chunk_len = int(gen_config.audio_chunk_duration * frame_rate / max(0.1, avg_tokens_per_char))
    min_chunk_chars = _stream_min_chunk_chars(payload)
    target_chunk_chars = max(min_chunk_chars, chunk_len)
    chunks = chunk_text_punctuation(text=text, chunk_len=target_chunk_chars, min_chunk_len=max(12, min_chunk_chars // 2))
    if not chunks:
        chunks = _text_chunks(text, _stream_target_chars(payload, text)) or [text]
    else:
        max_chunk_chars = max(min_chunk_chars * 2, int(target_chunk_chars * 1.35))
        bounded_chunks = []
        for chunk in chunks:
            if len(chunk) > max_chunk_chars:
                bounded_chunks.extend(_text_chunks(chunk, max_chunk_chars) or [chunk])
            else:
                bounded_chunks.append(chunk)
        chunks = bounded_chunks
    chunks = _merge_short_text_chunks(chunks, min_chunk_chars)

    reference_tokens = full_task.ref_audio_tokens[0]
    reference_text = full_task.ref_texts[0]
    reference_rms = full_task.ref_rms[0]
    first_chunk_tokens = None
    first_chunk_text = None

    for index, chunk in enumerate(chunks):
        started = time.monotonic()
        if reference_tokens is not None:
            target_len = model._estimate_target_tokens(chunk, reference_text, reference_tokens.size(-1), speed=speed)
            task = GenerationTask(
                batch_size=1,
                texts=[chunk],
                target_lens=[target_len],
                langs=[full_task.langs[0]],
                instructs=[None],
                ref_texts=[reference_text],
                ref_audio_tokens=[reference_tokens],
                ref_rms=[reference_rms],
                speed=[speed],
            )
        elif first_chunk_tokens is not None:
            target_len = model._estimate_target_tokens(chunk, first_chunk_text, first_chunk_tokens.size(-1), speed=speed)
            task = GenerationTask(
                batch_size=1,
                texts=[chunk],
                target_lens=[target_len],
                langs=[full_task.langs[0]],
                instructs=[None],
                ref_texts=[first_chunk_text],
                ref_audio_tokens=[first_chunk_tokens],
                ref_rms=[None],
                speed=[speed],
            )
        else:
            task = model._preprocess_all(
                text=chunk,
                language=language,
                instruct=instruct,
                preprocess_prompt=gen_config.preprocess_prompt,
                speed=speed,
            )
        import torch

        with _generation_lock:
            with torch.inference_mode():
                tokens = model._generate_iterative(task, gen_config)[0]
                samples = model._decode_and_post_process(tokens, task.ref_rms[0], gen_config)
        if first_chunk_tokens is None and reference_tokens is None:
            first_chunk_tokens = tokens
            first_chunk_text = chunk
        if hasattr(samples, "detach"):
            samples = samples.detach().cpu()
        yield index, chunk, samples, model.sampling_rate or 24000, int((time.monotonic() - started) * 1000)


def _synthesize(payload):
    global _model_error
    text = str(payload.get("text", "")).strip()
    if not text:
        raise ValueError("text is required")
    output_format = _normalized_output_format(payload)

    started = time.monotonic()
    try:
        samples, sample_rate = _generate_samples(payload, text)
    except ValueError:
        raise
    except Exception as error:
        if not FAKE_MODE and _looks_like_dtype_mismatch(error):
            import torch

            if _enable_dtype_fallback(torch):
                try:
                    samples, sample_rate = _generate_samples(payload, text)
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
        "audio": _audio_payload(audio, sample_rate, output_format),
        "visemeTimeline": _viseme_timeline(payload, text, samples, sample_rate),
        "metrics": {
            "duration_ms": duration_ms,
            "input_chars": len(text),
            "audio_bytes": len(audio),
        },
    }


def _stream_synthesize(handler, payload):
    global _model_error
    text = str(payload.get("text", "")).strip()
    if not text:
        raise ValueError("text is required")
    output_format = _normalized_output_format(payload)

    started = time.monotonic()
    handler.send_response(200)
    handler.send_header("Content-Type", "application/x-ndjson; charset=utf-8")
    handler.send_header("Cache-Control", "no-store")
    handler.send_header("X-Accel-Buffering", "no")
    handler.end_headers()
    count = 0
    audio_offset_ms = 0
    try:
        for index, chunk_text, samples, sample_rate, chunk_ms in _iter_synthesize_chunks(payload, text):
            audio = _audio_bytes_for_format(samples, sample_rate, output_format)
            viseme_timeline = _viseme_timeline(
                payload, chunk_text, samples, sample_rate, audio_offset_ms
            )
            handler.wfile.write(
                _json_line(
                    {
                        "status": "ok",
                        "type": "audio",
                        "format": output_format,
                        "sample_rate": sample_rate,
                        "channels": 1,
                        "chunkIndex": index,
                        "text": chunk_text,
                        "audio": _audio_payload(audio, sample_rate, output_format),
                        "visemeTimeline": viseme_timeline,
                        "metrics": {
                            "duration_ms": chunk_ms,
                            "input_chars": len(chunk_text),
                            "audio_bytes": len(audio),
                        },
                    }
                )
            )
            handler.wfile.flush()
            count += 1
            audio_offset_ms += viseme_timeline["durationMs"]
        handler.wfile.write(
            _json_line(
                {
                    "status": "ok",
                    "type": "done",
                    "chunks": count,
                    "audioDurationMs": audio_offset_ms,
                    "metrics": {
                        "duration_ms": int((time.monotonic() - started) * 1000),
                        "input_chars": len(text),
                    },
                }
            )
        )
        handler.wfile.flush()
        _model_error = None
    except Exception as error:
        if not isinstance(error, ValueError):
            _model_error = str(error)
        try:
            handler.wfile.write(
                _json_line(
                    {
                        "status": "error",
                        "type": "error",
                        "message": str(error),
                        "chunks": count,
                    }
                )
            )
            handler.wfile.flush()
        except OSError:
            pass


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
                    "engine": "omnivoice",
                    "model_path": MODEL_PATH,
                    "required_device": REQUIRED_DEVICE,
                    "device": device,
                    "dtype": _model_dtype,
                    "ready": ready,
                    "fake": FAKE_MODE,
                    "loaded": _model is not None,
                    "prewarm": PREWARM,
                    "warmed": not PREWARM or _warmup_state == "ready",
                    "warmup_state": _warmup_state,
                    "warmup_ms": _warmup_duration_ms,
                    "warmup_error": _warmup_error,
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
                    "engine": "omnivoice",
                    "model_path": MODEL_PATH,
                    "required_device": REQUIRED_DEVICE,
                    "device": device,
                    "dtype": _model_dtype,
                    "dtype_policy": TORCH_DTYPE,
                    "ready": ready,
                    "loaded": _model is not None,
                    "prewarm": PREWARM,
                    "warmed": not PREWARM or _warmup_state == "ready",
                    "warmup_state": _warmup_state,
                    "warmup_ms": _warmup_duration_ms,
                    "warmup_error": _warmup_error,
                    "fake": FAKE_MODE,
                    "detail": detail,
                    "error": _model_error or (detail if not ready else None),
                    "language": DEFAULT_LANGUAGE,
                    "voice_mode": DEFAULT_VOICE_MODE,
                    "format": DEFAULT_FORMAT,
                },
            )
            return
        _json_response(self, 404, {"status": "error", "message": "not found"})

    def do_POST(self):
        route = self.path.split("?", 1)[0]
        if route not in ("/v1/synthesize", "/v1/synthesize/stream"):
            _json_response(self, 404, {"status": "error", "message": "not found"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            payload = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
            if route == "/v1/synthesize/stream":
                _stream_synthesize(self, payload)
            else:
                _json_response(self, 200, _synthesize(payload))
        except ValueError as error:
            _json_response(self, 400, {"status": "error", "message": str(error)})
        except Exception as error:
            _write_status("failed", False, str(error))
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

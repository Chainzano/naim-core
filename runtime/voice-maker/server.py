#!/usr/bin/env python3
import base64
import io
import json
import math
import os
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
REQUIRED_DEVICE = os.environ.get("NAIM_VOICE_MAKER_REQUIRED_DEVICE", "gpu").lower()
TORCH_DTYPE = os.environ.get("NAIM_VOICE_MAKER_TORCH_DTYPE", "auto").lower()
FAKE_MODE = os.environ.get("NAIM_VOICE_MAKER_FAKE", "0") == "1"
STATUS_PATH = os.environ.get(
    "NAIM_VOICE_MAKER_RUNTIME_STATUS_PATH",
    "/tmp/naim-voice-maker-runtime-status.json",
)

_model = None
_model_error = None
_model_device = None
_model_dtype = None
_model_dtype_override = None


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
        "detail": detail,
        "updated_at_ms": int(time.time() * 1000),
    }
    try:
        os.makedirs(os.path.dirname(STATUS_PATH), exist_ok=True)
        with open(STATUS_PATH, "w", encoding="utf-8") as output:
            json.dump(payload, output)
    except OSError:
        pass


def _json_response(handler, status, payload):
    body = json.dumps(payload, ensure_ascii=False).encode("utf-8")
    handler.send_response(status)
    handler.send_header("Content-Type", "application/json")
    handler.send_header("Content-Length", str(len(body)))
    handler.end_headers()
    handler.wfile.write(body)


def _wav_bytes(samples, sample_rate):
    pcm = bytearray()
    for sample in samples:
        clipped = max(-1.0, min(1.0, float(sample)))
        pcm.extend(int(clipped * 32767.0).to_bytes(2, "little", signed=True))
    output = io.BytesIO()
    with wave.open(output, "wb") as wav:
        wav.setnchannels(1)
        wav.setsampwidth(2)
        wav.setframerate(sample_rate)
        wav.writeframes(bytes(pcm))
    return output.getvalue()


def _fake_audio(text):
    sample_rate = 24000
    duration = min(3.0, max(0.4, len(text) / 45.0))
    count = int(sample_rate * duration)
    freq = 220.0
    return [
        0.15 * math.sin(2.0 * math.pi * freq * index / sample_rate)
        for index in range(count)
    ], sample_rate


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


def _generate_samples(payload, text):
    if FAKE_MODE:
        samples, sample_rate = _fake_audio(text)
        return samples, sample_rate

    model = _load_model()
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
    for key in ("speed", "duration", "num_step", "language"):
        if key in payload:
            kwargs[key] = payload[key]
    generated = model.generate(**kwargs)
    return generated[0], 24000


def _synthesize(payload):
    global _model_error
    text = str(payload.get("text", "")).strip()
    if not text:
        raise ValueError("text is required")
    output_format = str(payload.get("format") or DEFAULT_FORMAT).lower()
    if output_format != "wav":
        raise ValueError("only wav output is supported in this runtime contract")

    started = time.monotonic()
    try:
        samples, sample_rate = _generate_samples(payload, text)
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

    audio = _wav_bytes(samples, sample_rate)
    duration_ms = int((time.monotonic() - started) * 1000)
    return {
        "status": "ok",
        "format": "wav",
        "sample_rate": sample_rate,
        "audio": {"encoding": "base64", "content_base64": base64.b64encode(audio).decode("ascii")},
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
            ready = False
            detail = ""
            device = _model_device
            if FAKE_MODE:
                ready = True
            elif not os.path.exists(MODEL_PATH):
                detail = "OMNIVOICE_MODEL_PATH does not exist: " + MODEL_PATH
            elif _model_error is not None:
                detail = _model_error
            else:
                try:
                    device = _probe_required_device()
                    ready = True
                except Exception as error:
                    detail = str(error)
            _json_response(
                self,
                200,
                {
                    "status": "ok",
                    "engine": "omnivoice",
                    "model_path": MODEL_PATH,
                    "required_device": REQUIRED_DEVICE,
                    "device": device,
                    "dtype": _model_dtype,
                    "ready": ready,
                    "fake": FAKE_MODE,
                    "detail": detail,
                },
            )
            return
        if self.path.split("?", 1)[0] == "/v1/status":
            _json_response(
                self,
                200,
                {
                    "status": "ok",
                    "engine": "omnivoice",
                    "model_path": MODEL_PATH,
                    "required_device": REQUIRED_DEVICE,
                    "device": _model_device,
                    "dtype": _model_dtype,
                    "dtype_policy": TORCH_DTYPE,
                    "loaded": _model is not None,
                    "fake": FAKE_MODE,
                    "error": _model_error,
                    "language": DEFAULT_LANGUAGE,
                    "voice_mode": DEFAULT_VOICE_MODE,
                    "format": DEFAULT_FORMAT,
                },
            )
            return
        _json_response(self, 404, {"status": "error", "message": "not found"})

    def do_POST(self):
        if self.path.split("?", 1)[0] != "/v1/synthesize":
            _json_response(self, 404, {"status": "error", "message": "not found"})
            return
        try:
            length = int(self.headers.get("Content-Length", "0"))
            payload = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
            _json_response(self, 200, _synthesize(payload))
        except ValueError as error:
            _json_response(self, 400, {"status": "error", "message": str(error)})
        except Exception as error:
            _write_status("failed", False, str(error))
            _json_response(self, 503, {"status": "error", "message": str(error)})

    def log_message(self, fmt, *args):
        print("voice-maker " + fmt % args, flush=True)


if __name__ == "__main__":
    _write_status("running", FAKE_MODE or os.path.exists(MODEL_PATH))
    ThreadingHTTPServer((HOST, PORT), Handler).serve_forever()

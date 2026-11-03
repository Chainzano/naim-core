"""Serve a trained CTC package through the NAIM Voice Listener contract."""
import io
import json
import os
import re
import threading
import time
import uuid
from pathlib import Path

import numpy as np
import torch

from audio_ctc import CTCReader, Vocabulary, load_encoder


def language_hint(*values):
    for value in values:
        value = str(value or "").strip().lower()
        value = {"russian": "ru", "русский": "ru", "english": "en"}.get(value, value)
        if value != "auto" and re.fullmatch(r"[a-z0-9_-]{2,8}", value):
            return value
    return ""


def frame_predictions(logits, blank_bias=0):
    if blank_bias:
        values, tokens = logits[..., 1:].max(-1)
        # Compare only the blank column in FP32. Equal scores select blank.
        ids = torch.where(logits[..., 0].float() + blank_bias >= values.float(), 0, tokens + 1)
    else:
        ids = logits.argmax(-1)
    spoken = ids != 0
    selected = logits[spoken]
    if blank_bias:
        selected = selected.float()
        selected[..., 0] += blank_bias
    probabilities = selected.softmax(-1, dtype=torch.float32)
    return ids, probabilities.gather(-1, ids[spoken].unsqueeze(-1)).squeeze(-1)


def strip_wake_phrase(text, phrase):
    match = re.match(re.escape(phrase) + r"(?=$|[\s,.:;\-])", text, re.IGNORECASE) if phrase else None
    return (text[match.end():].lstrip(" ,.:;-\t\n") if match else text), bool(match)


class SpeechEngine:
    def __init__(self, artifact, device="cuda"):
        from safetensors.torch import load_file
        from transformers import AutoFeatureExtractor
        self.artifact = Path(artifact)
        self.config = json.loads((self.artifact / "asr-config.json").read_text(encoding="utf-8"))
        from speech_diagnostics import validate_options
        validate_options(self.config)
        if self.config.get("ctc_search", "greedy") == "flashlight":
            from flashlight.lib.text.decoder import LexiconFreeDecoder
        self.device = torch.device(device)
        if self.device.type != "cuda" or not torch.cuda.is_available():
            raise ValueError("ASR requires a CUDA GPU; CPU fallback is disabled")
        dtype = torch.bfloat16
        encoder = load_encoder(self.artifact, dtype=dtype).requires_grad_(False)
        self.vocabulary = Vocabulary(self.artifact, self.config["decoder"])
        self.language_model = None
        if self.config.get("ctc_lm_path"):
            if self.vocabulary.decoder != "word_embeddings":
                raise ValueError("word language models require the saved word reader")
            from speech_language_model import checked_model
            self.language_model = checked_model(self.artifact, self.config)
        self.model = CTCReader(encoder, self.vocabulary, {**self.config, "method": "ctc_head"})
        missing, unexpected = self.model.load_state_dict(load_file(str(self.artifact / "reader.safetensors")), strict=False)
        if unexpected or any(not key.startswith("encoder.") for key in missing):
            raise ValueError("CTC reader package is incomplete or incompatible")
        self.model.to(self.device).eval()
        self.extractor = AutoFeatureExtractor.from_pretrained(self.artifact)
        from speech_frontend import GpuAudioFrontend
        self.frontend = GpuAudioFrontend(self.extractor, self.device)
        self.punctuator = None
        if (self.artifact / "punctuation" / "config.json").exists():
            from speech_punctuation import Punctuator
            self.punctuator = Punctuator(self.artifact / "punctuation", self.vocabulary,
                                         self.model.prototypes, self.device)
        self.lock = threading.Lock()

    def transcribe(self, audio, language="auto", capture_scores=False, *, decoder_probe=None):
        if not len(audio) or not np.isfinite(audio).all():
            raise ValueError("audio is empty or contains invalid samples")
        if len(audio) / 16000 > float(os.environ.get("VOICE_MAX_AUDIO_SECONDS", "3600")):
            raise ValueError("audio exceeds the configured duration limit")
        started = time.monotonic()
        text, confidence = "", 0.0
        captured = []
        alternatives, chunks = [{"tokens": [], "score": 0.0}], 0
        probe = None
        if decoder_probe is not None:
            from speech_decoder import probe_options
            probe = probe_options(decoder_probe)
        if np.sqrt(np.mean(np.square(audio, dtype=np.float64))) >= float(os.environ.get("VOICE_ASR_MIN_RMS", "0.0002")):
            if len(audio) <= self.extractor.frame_length // 2:
                raise ValueError("speech recording is too short for the audio frontend")
            with self.lock, torch.inference_mode():
                paths, posteriors = [], []
                chunk = int(float(self.config.get("chunk_seconds", 20)) * 16000)
                overlap = int(float(self.config.get("overlap_seconds", 1)) * 16000)
                core = chunk - 2 * overlap
                if core <= 0:
                    raise ValueError("chunk duration must exceed twice the overlap")
                for start in range(0, len(audio), core):
                    chunks += 1
                    end = min(start + core, len(audio))
                    if np.sqrt(np.mean(np.square(audio[start:end], dtype=np.float64))) < float(os.environ.get("VOICE_ASR_MIN_RMS", "0.0002")):
                        paths.append(torch.zeros(1, dtype=torch.long))
                        if capture_scores:
                            captured.append({"blank": torch.ones(1), "spoken": torch.full((1,), -float("inf")), "tokens": torch.ones(1, dtype=torch.long)})
                        posteriors.append(torch.empty(0))
                        if probe:
                            from speech_decoder import combine_paths
                            alternatives = combine_paths(alternatives, [{"tokens": [0], "score": 0.0}], probe["n_best"])
                        continue
                    window_start, window_end = max(0, start - overlap), min(len(audio), end + overlap)
                    features = self.frontend([audio[window_start:window_end]])
                    with torch.autocast("cuda", dtype=torch.bfloat16):
                        result = self.model(input_features=features["input_features"], input_features_mask=features["input_features_mask"])
                        logits = result["logits"][0, :int(result["frame_lengths"][0])]
                    left = round((start - window_start) * len(logits) / (window_end - window_start))
                    right = round((end - window_start) * len(logits) / (window_end - window_start))
                    selected_logits = logits[left:right]
                    if capture_scores:
                        values, tokens = selected_logits[:, 1:].max(-1)
                        captured.append({"blank": selected_logits[:, 0].float().cpu(), "spoken": values.float().cpu(),
                                         "tokens": (tokens + 1).cpu()})
                    from speech_diagnostics import blank_bias
                    ids, probabilities = frame_predictions(selected_logits, blank_bias(self.config, language))
                    from speech_decoder import beam_path, search_enabled
                    if search_enabled(self.config, language):
                        ids = beam_path(selected_logits, blank_bias(self.config, language), self.config,
                                        self.vocabulary, self.language_model)
                    if probe:
                        from speech_decoder import beam_hypotheses, combine_paths
                        search = {**self.config, **probe, "ctc_search": "flashlight"}
                        if not search_enabled(search, language):
                            search.pop("ctc_lm_path", None)
                            search["ctc_lm_weight"] = 0
                        choices = beam_hypotheses(selected_logits, blank_bias(self.config, language), search,
                                                  self.vocabulary, self.language_model if search.get("ctc_lm_path") else None,
                                                  count=probe["n_best"])
                        alternatives = combine_paths(alternatives, choices, probe["n_best"])
                    paths.append(ids.cpu())
                    posteriors.append(probabilities.cpu())
                path = torch.cat(paths).tolist()
                text = self.vocabulary.decode(path)
                if self.punctuator and text:
                    text = self.punctuator(text)
                emitted = torch.cat(posteriors)
                confidence = emitted.mean().item() if emitted.numel() else 0.0
        audio_ms = round(len(audio) / 16)
        wake_phrase = os.environ.get("VOICE_LISTENER_WAKE_PHRASE", os.environ.get("NAIM_VOICE_LISTENER_WAKE_PHRASE", "")).strip()
        text, wake_detected = strip_wake_phrase(text, wake_phrase)
        result = {"text": text, "transcript": text, "language": language,
                "asr_confidence": confidence, "confidence_kind": "ctc_posterior_uncalibrated",
                "segments": [{"text": text, "start_ms": 0, "end_ms": audio_ms, "confidence": confidence}] if text else [],
                "audio_duration_ms": audio_ms, "duration_ms": round((time.monotonic() - started) * 1000),
                "request_id": uuid.uuid4().hex, "wake_phrase_detected": wake_detected,
                "wake_phrase": wake_phrase, "engine": "gemma-ctc"}
        if capture_scores:
            result["_ctc_scores"] = {key: torch.cat([chunk[key] for chunk in captured]) if captured else torch.empty(0, dtype=torch.long if key == "tokens" else torch.float32)
                                     for key in ["blank", "spoken", "tokens"]}
        if probe:
            unique = {}
            for choice in alternatives:
                candidate = strip_wake_phrase(self.vocabulary.decode(choice["tokens"]), wake_phrase)[0]
                if candidate not in unique or choice["score"] > unique[candidate]:
                    unique[candidate] = choice["score"]
            result["_decoder_probe"] = {"options": probe, "chunks": chunks,
                "hypotheses": [{"text": candidate, "score": score} for candidate, score in unique.items()]}
        return result


def create_app(engine):
    import soundfile as sf
    from fastapi import FastAPI, Request
    from fastapi.responses import JSONResponse
    from starlette.formparsers import MultiPartException, MultiPartParser
    app = FastAPI(title="NAIM CTC Voice Listener", docs_url=None, redoc_url=None)

    @app.get("/health")
    def health():
        return {"status": "ok", "engine": "gemma-ctc", "api_owner": "naim", "model_path": str(engine.artifact),
                "languages": engine.config.get("languages", []), "device": str(getattr(engine, "device", "unknown")),
                "cpu_fallback": False}

    async def transcribe(request: Request):
        try:
            limit = int(os.environ.get("VOICE_BODY_LIMIT_BYTES", "134217728"))
            raw = bytearray()
            async for part in request.stream():
                if len(raw) + len(part) > limit:
                    return JSONResponse({"error": "audio payload is too large"}, status_code=413)
                raw.extend(part)
            # Multipart audio is handled by the standard Starlette parser.
            content_type = request.headers.get("content-type", "").lower()
            form_language = ""
            if "multipart/form-data" in content_type:
                async def multipart_stream():
                    yield bytes(raw)
                form = await MultiPartParser(request.headers, multipart_stream(), max_part_size=limit).parse()
                try:
                    file = form.get("file") or form.get("audio")
                    if file is None or not hasattr(file, "read"):
                        raise ValueError("multipart request has no audio file")
                    raw = await file.read()
                    form_language = language_hint(*(form.get(key) for key in ("language", "preferred_language", "preferredLanguage")))
                finally:
                    await form.close()
            if "pcm" in content_type or request.url.path.endswith("/pcm"):
                rate = int(request.query_params.get("sample_rate", request.query_params.get("sampleRate", request.query_params.get("rate", "16000"))))
                channels = int(request.query_params.get("channels", "1"))
                encoding = request.headers.get("x-maglev-pcm-encoding", "s16le")
                if rate != 16000 or channels != 1 or encoding not in ["s16le", "pcm_s16le", "pcm-s16le"] or len(raw) % 2:
                    raise ValueError("voice PCM input must be mono 16 kHz signed 16-bit little-endian samples")
                audio = np.frombuffer(raw, dtype="<i2").astype(np.float32) / 32768
            else:
                from scipy.signal import resample_poly
                from math import gcd
                audio, rate = sf.read(io.BytesIO(raw), dtype="float32", always_2d=True)
                audio = audio.mean(axis=1)
                if rate != 16000:
                    common = gcd(rate, 16000)
                    audio = resample_poly(audio, 16000 // common, rate // common).astype(np.float32)
            language = language_hint(*(request.query_params.get(key) for key in ("language", "preferred_language", "preferredLanguage")),
                form_language, request.headers.get("x-naim-voice-language"), request.headers.get("x-maglev-voice-language")) or os.environ.get("VOICE_ASR_LANGUAGE", "auto")
            from starlette.concurrency import run_in_threadpool
            result = await run_in_threadpool(engine.transcribe, audio, language)
            result["input_bytes"] = len(raw)
            return result
        except (ValueError, RuntimeError, MultiPartException) as error:
            return JSONResponse({"error": str(error)}, status_code=422)

    app.add_api_route("/v1/transcribe", transcribe, methods=["POST"])
    app.add_api_route("/v1/transcribe/pcm", transcribe, methods=["POST"])
    app.add_api_route("/api/asr/transcribe", transcribe, methods=["POST"])
    return app


if __name__ == "__main__":
    import uvicorn
    artifact = os.environ.get("VOICE_ASR_MODEL_PATH") or os.environ.get("WHISPER_MODEL_PATH")
    if not artifact:
        raise ValueError("VOICE_ASR_MODEL_PATH must select a trained CTC package")
    from progress import atomic_json
    status_path = os.environ.get("NAIM_VOICE_MODULE_RUNTIME_STATUS_PATH") or os.environ.get("NAIM_RUNTIME_STATUS_PATH", "")
    def write_status(phase, ready):
        if status_path:
            atomic_json(status_path, {"plane_name": os.environ.get("NAIM_PLANE_NAME", ""),
                "instance_name": os.environ.get("NAIM_INSTANCE_NAME", ""), "instance_role": "voice-module",
                "node_name": os.environ.get("NAIM_NODE_NAME", ""), "runtime_backend": "gemma-ctc",
                "runtime_phase": phase, "model_path": artifact, "runtime_pid": os.getpid(), "engine_pid": os.getpid(),
                "ready": ready, "launch_ready": ready, "inference_ready": ready, "active_model_ready": ready})
    write_status("loading", False)
    try:
        engine = SpeechEngine(artifact, os.environ.get("VOICE_ASR_DEVICE", "cuda"))
    except Exception:
        write_status("failed", False)
        raise
    write_status("running", True)
    uvicorn.run(create_app(engine), host=os.environ.get("HOST", "0.0.0.0"), port=int(os.environ.get("PORT", "18140")))

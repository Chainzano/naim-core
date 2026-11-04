"""Bounded acoustic phoneme alignment. Loaded in the gateway worker process."""

import base64
import math
import os
import time
import unicodedata

MODEL = "facebook/wav2vec2-xlsr-53-espeak-cv-ft"
REVISION = "2c733782da5604684829819a5eb744c193fe9398"
SCHEMA = "maglev.voice.phoneme-timeline.v1"
_engine = None
_vad = None


def _warm_vad():
    global _vad
    if _vad is None:
        from silero_vad import load_silero_vad
        _vad = load_silero_vad(onnx=True)
    return _vad


def warmup():
    global _engine
    if _engine is None:
        import torch
        from transformers import AutoFeatureExtractor, Wav2Vec2ForCTC

        import gc
        os.environ.setdefault("HF_HUB_OFFLINE", "1")
        torch.set_num_threads(4)
        requested = os.environ.get("NAIM_VOICE_ALIGNMENT_DEVICE", "auto")
        if requested not in ("auto", "cpu", "cuda"):
            raise ValueError("alignment device must be auto, cpu or cuda")
        device = "cuda" if requested != "cpu" and torch.cuda.is_available() else "cpu"
        cache = os.environ.get("NAIM_VOICE_ALIGNMENT_CACHE")
        from huggingface_hub import hf_hub_download
        import json

        with open(hf_hub_download(MODEL, "vocab.json", revision=REVISION, cache_dir=cache, local_files_only=True)) as stream:
            vocab = json.load(stream)

        def load(target):
            dtype = torch.float16 if target == "cuda" else torch.float32
            extractor = AutoFeatureExtractor.from_pretrained(MODEL, revision=REVISION, cache_dir=cache, local_files_only=True)
            model = Wav2Vec2ForCTC.from_pretrained(MODEL, revision=REVISION, cache_dir=cache, local_files_only=True, dtype=dtype)
            model.eval().to(target)
            with torch.inference_mode():
                model(torch.zeros(1, 16000, device=target, dtype=dtype))
            return torch, extractor, model, vocab, target, dtype

        fallback = False
        try:
            _engine = load(device)
        except RuntimeError as error:
            if device != "cuda" or "out of memory" not in str(error).lower():
                raise
            fallback = True
        if fallback:
            # Leave the exception scope before collecting a partial GPU model.
            gc.collect()
            torch.cuda.empty_cache()
            _engine = load("cpu")
    _warm_vad()
    return {"status": "ready", "model": MODEL, "revision": REVISION, "device": _engine[4]}


def normalize_phone(value):
    value = unicodedata.normalize("NFC", value)
    return value.replace("ˈ", "").replace("ˌ", "").replace("͡", "").replace("g", "ɡ")


def target_phones(payload, vocab):
    supplied = payload.get("phonemes")
    if isinstance(supplied, list) and supplied:
        phones = [normalize_phone(p) for p in supplied if isinstance(p, str) and p not in ("|", "_")]
        if phones and all(p in vocab for p in phones):
            return phones, "response"
    from phonemizer import phonemize
    from phonemizer.separator import Separator

    language = str(payload.get("language", "ru")).split("-")[0]
    if language not in ("ru", "en", "de"):
        raise ValueError("unsupported alignment language")
    text = payload.get("text")
    if not isinstance(text, str) or not text.strip() or len(text.encode()) > 16384:
        raise ValueError("invalid alignment text")
    ipa = phonemize(
        text, language="en-us" if language == "en" else language,
        backend="espeak", separator=Separator(phone=" ", word=" | ", syllable=""),
        strip=True, preserve_punctuation=False, with_stress=False,
        language_switch="remove-flags",
    )
    phones = [normalize_phone(p) for p in ipa.split() if p != "|"]
    if not phones or len(phones) > 4096 or any(p not in vocab for p in phones):
        raise ValueError("phoneme vocabulary mismatch")
    return phones, "speech_text"


def acoustic_phone_key(phone):
    phone = normalize_phone(phone).rstrip("0123456789")
    for mark in ("ʲ", "ʰ", "ː", "ˑ", "̃", "̩"):
        phone = phone.replace(mark, "")
    return {"ɑ": "a", "u\"": "u", "u.": "u", "ɭ": "l"}.get(phone, phone)


def phone_intervals(phones, anchors, regions, confidences, total_frames):
    """Partition each detected speech region at adjacent CTC anchor midpoints.

    CTC transitions are sparse acoustic anchors, not complete phone intervals.
    Never extend one phone across detected silence or replace its label.
    """
    if not (len(phones) == len(anchors) == len(confidences)):
        raise ValueError("inconsistent phoneme anchors")
    if any(not math.isfinite(a) or a < 0 for a in anchors):
        raise ValueError("invalid phoneme anchor")
    if any(a >= b for a, b in zip(anchors, anchors[1:])):
        raise ValueError("non-increasing phoneme anchors")
    cues = []
    previous = 0
    for region in regions:
        start, end = int(region["startFrame"]), int(region["endFrame"])
        if start < previous or start < 0 or end <= start or end > total_frames:
            raise ValueError("invalid speech region")
        previous = end
        indices = [i for i, anchor in enumerate(anchors) if start <= anchor < end]
        for position, i in enumerate(indices):
            first = start if position == 0 else round((anchors[indices[position - 1]] + anchors[i]) / 2)
            last = end if position + 1 == len(indices) else round((anchors[i] + anchors[indices[position + 1]]) / 2)
            if last > first:
                cues.append({"phoneme": phones[i], "startFrame": first,
                             "endFrame": last, "confidence": confidences[i]})
    if len(cues) != len(phones):
        raise ValueError("phoneme anchor outside detected speech")
    return cues


def align(payload):
    started = time.monotonic()
    result = {"schema": SCHEMA, "status": "unavailable", "cues": []}
    try:
        rate = payload.get("sampleRate")
        if type(rate) is not int or not 8000 <= rate <= 48000:
            raise ValueError("invalid alignment sample rate")
        encoded = payload.get("pcmBase64", "")
        if not isinstance(encoded, str) or len(encoded) > 2560000:
            raise ValueError("alignment PCM exceeds limit")
        pcm = base64.b64decode(encoded, validate=True)
        if len(pcm) % 2 or not rate // 10 <= len(pcm) // 2 <= rate * 20:
            raise ValueError("alignment audio must contain 0.1 to 20 seconds of mono PCM16")
        import numpy as np
        from scipy.signal import resample_poly
        import ctc_segmentation as ctc
        from silero_vad import get_speech_timestamps

        warmup()
        torch, extractor, model, vocab, device, dtype = _engine
        phones, source = target_phones(payload, vocab)
        audio = np.frombuffer(pcm, dtype="<i2").astype(np.float32) / 32768.0
        divisor = math.gcd(rate, 16000)
        audio = resample_poly(audio, 16000 // divisor, rate // divisor)
        inputs = extractor(audio, sampling_rate=16000, return_tensors="pt")
        with torch.inference_mode():
            logits = model(inputs.input_values.to(device=device, dtype=dtype)).logits[0].float()
            log_probs = logits.log_softmax(-1).cpu().numpy()
        config = ctc.CtcSegmentationParameters(
            char_list=[p for p, _ in sorted(vocab.items(), key=lambda item: item[1])],
            blank=model.config.pad_token_id, index_duration=model.config.inputs_to_logits_ratio / 16000,
            min_window_size=log_probs.shape[0] + 1, max_window_size=log_probs.shape[0] + 1,
            preamble_transition_cost_zero=False,
        )
        targets, indices = ctc.prepare_token_list(config, [np.array([vocab[p] for p in phones])])
        timings, probabilities, states = ctc.ctc_segmentation(config, log_probs, targets)
        # Transition times locate CTC activations. Their midpoint partitions need
        # real speech edges; the final activation must not become a 20 ms vowel.
        detected = get_speech_timestamps(
            torch.from_numpy(audio), _warm_vad(), sampling_rate=16000,
            threshold=0.15, neg_threshold=0.075, min_speech_duration_ms=32,
            min_silence_duration_ms=100, speech_pad_ms=32,
        )
        total_frames = len(pcm) // 2
        regions = [{"startFrame": max(0, round(r["start"] * rate / 16000)),
                    "endFrame": min(total_frames, round(r["end"] * rate / 16000))}
                   for r in detected]
        first = int(indices[0]) + 1
        anchors = [(float(timings[first + i]) + config.index_duration / 2) * rate
                   for i in range(len(phones))]
        aliases = {}
        for phone, token in vocab.items():
            aliases.setdefault(acoustic_phone_key(phone), []).append(token)
        intervals = phone_intervals(phones, anchors, regions, [0.0] * len(phones), total_frames)
        for cue in intervals:
            lo = max(0, int(cue["startFrame"] / rate / config.index_duration))
            hi = min(len(log_probs), max(lo + 1, math.ceil(cue["endFrame"] / rate / config.index_duration)))
            tokens = aliases.get(acoustic_phone_key(cue["phoneme"]), [vocab[cue["phoneme"]]])
            cue["confidence"] = min(1.0, float(np.exp(log_probs[lo:hi][:, tokens]).sum(axis=1).max()))
        if not intervals or sum(c["confidence"] for c in intervals) / len(intervals) < 0.20:
            raise ValueError("low acoustic confidence")
        result.update(status="ready", sampleRate=rate, totalFrames=total_frames,
                      source=source, cues=intervals, speechRegions=regions,
                      timingMethod="ctc-midpoints-silero-vad-v2", labelSubstitutions=0,
                      lowConfidencePhones=sum(c["confidence"] < 0.15 for c in intervals))
        if device == "cuda":
            result["peakGpuBytes"] = torch.cuda.max_memory_allocated()
    except Exception as error:
        result["reason"] = str(error)[:240]
    result["alignmentMs"] = round((time.monotonic() - started) * 1000)
    return result

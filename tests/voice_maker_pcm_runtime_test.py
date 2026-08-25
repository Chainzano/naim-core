#!/usr/bin/env python3
"""Validate a live Voice Maker PCM stream without audio-container fallbacks."""

from __future__ import annotations

import argparse
import array
import http.client
import json
import math
import time
from urllib.parse import urlparse


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--url", required=True)
    parser.add_argument("--voice", required=True)
    parser.add_argument("--language", required=True)
    parser.add_argument("--text", required=True)
    parser.add_argument("--sample-rate", type=int, default=24_000)
    parser.add_argument("--timeout", type=float, default=120.0)
    parser.add_argument("--max-first-byte", type=float, default=10.0)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    target = urlparse(args.url)
    if target.scheme not in {"http", "https"} or not target.hostname:
        raise SystemExit("--url must be an HTTP or HTTPS URL")

    payload = json.dumps(
        {
            "model": "qwen3-tts",
            "input": args.text,
            "voice": args.voice,
            "language": args.language,
            "response_format": "pcm",
            "stream": True,
        },
        ensure_ascii=False,
    ).encode("utf-8")
    connection_class = (
        http.client.HTTPSConnection if target.scheme == "https" else http.client.HTTPConnection
    )
    connection = connection_class(target.hostname, target.port, timeout=args.timeout)
    path = target.path or "/v1/audio/speech"
    if target.query:
        path += "?" + target.query

    started = time.monotonic()
    connection.request(
        "POST",
        path,
        body=payload,
        headers={"Content-Type": "application/json", "Accept": "audio/pcm"},
    )
    response = connection.getresponse()
    headers_at = time.monotonic()
    read_available = getattr(response, "read1", None)
    first = read_available(4096) if callable(read_available) else response.read(1)
    first_byte_at = time.monotonic()
    body = first + response.read()
    completed_at = time.monotonic()
    connection.close()

    content_type = response.getheader("Content-Type", "")
    if response.status != 200:
        raise SystemExit(f"HTTP {response.status}: {body[:512]!r}")
    normalized_content_type = content_type.lower().replace(" ", "")
    if not normalized_content_type.startswith("audio/pcm"):
        raise SystemExit(f"unexpected Content-Type: {content_type!r}")
    if "format=s16le" not in normalized_content_type:
        raise SystemExit(f"PCM byte order is not explicit: {content_type!r}")
    if not body or len(body) % 2:
        raise SystemExit(f"invalid PCM byte count: {len(body)}")
    if body.startswith((b"RIFF", b"OggS", b"ID3")):
        raise SystemExit("audio container header found in strict PCM response")

    samples = array.array("h")
    samples.frombytes(body)
    if samples.itemsize != 2:
        raise SystemExit("host does not use 16-bit signed short samples")
    peak = max(map(abs, samples), default=0)
    rms = math.sqrt(sum(sample * sample for sample in samples) / len(samples))
    clipped = sum(abs(sample) >= 32760 for sample in samples)
    first_byte_seconds = first_byte_at - started
    result = {
        "status": response.status,
        "content_type": content_type,
        "voice_profile": response.getheader("X-Voice-Profile", ""),
        "header_seconds": round(headers_at - started, 3),
        "first_pcm_seconds": round(first_byte_seconds, 3),
        "total_seconds": round(completed_at - started, 3),
        "bytes": len(body),
        "audio_seconds": round(len(samples) / args.sample_rate, 3),
        "rms": round(rms, 1),
        "peak": peak,
        "clipped_samples": clipped,
    }
    print(json.dumps(result, ensure_ascii=False, indent=2))

    if first_byte_seconds > args.max_first_byte:
        raise SystemExit(
            f"first PCM byte took {first_byte_seconds:.3f}s; limit is {args.max_first_byte:.3f}s"
        )
    if rms < 50 or peak < 200:
        raise SystemExit("PCM signal is silent or too weak")
    if clipped > max(4, len(samples) // 1000):
        raise SystemExit("PCM signal contains too many clipped samples")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

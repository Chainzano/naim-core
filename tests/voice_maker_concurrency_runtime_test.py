#!/usr/bin/env python3
"""Validate live Voice Maker admission control and concurrent PCM output."""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import threading
import time
import urllib.error
import urllib.request


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--url", required=True)
    parser.add_argument("--voice", required=True)
    parser.add_argument("--language", default="en")
    parser.add_argument("--requests", type=int, default=5)
    parser.add_argument("--accepted", type=int, default=4)
    parser.add_argument("--timeout", type=float, default=120.0)
    return parser.parse_args()


def main() -> int:
    args = parse_args()
    barrier = threading.Barrier(args.requests)

    def synthesize(index: int) -> dict:
        payload = json.dumps(
            {
                "model": "qwen3-tts",
                "input": (
                    "Concurrent streaming validation request number "
                    f"{index}. The complete final sentence must remain audible."
                ),
                "voice": args.voice,
                "language": args.language,
                "response_format": "pcm",
                "stream": True,
            }
        ).encode("utf-8")
        request = urllib.request.Request(
            args.url,
            data=payload,
            headers={"Content-Type": "application/json", "Accept": "audio/pcm"},
            method="POST",
        )
        barrier.wait()
        started = time.monotonic()
        try:
            with urllib.request.urlopen(request, timeout=args.timeout) as response:
                body = response.read()
                return {
                    "index": index,
                    "status": response.status,
                    "seconds": round(time.monotonic() - started, 3),
                    "bytes": len(body),
                }
        except urllib.error.HTTPError as error:
            error.read()
            return {
                "index": index,
                "status": error.code,
                "seconds": round(time.monotonic() - started, 3),
                "bytes": 0,
            }

    with concurrent.futures.ThreadPoolExecutor(max_workers=args.requests) as pool:
        results = list(pool.map(synthesize, range(1, args.requests + 1)))
    print(json.dumps(results, indent=2))

    accepted = [item for item in results if item["status"] == 200]
    rejected = [item for item in results if item["status"] == 429]
    if len(accepted) != args.accepted:
        raise SystemExit(f"expected {args.accepted} accepted requests, got {len(accepted)}")
    if len(rejected) != args.requests - args.accepted:
        raise SystemExit("unexpected admission-control result")
    if any(item["bytes"] <= 0 or item["bytes"] % 2 for item in accepted):
        raise SystemExit("an accepted response did not contain complete PCM samples")
    if any(item["seconds"] > 2.0 for item in rejected):
        raise SystemExit("an excess request was not rejected promptly")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

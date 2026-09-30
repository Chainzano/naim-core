#!/usr/bin/env python3
"""Run repeatable CASI model checks for arithmetic, recall, and direct output."""

import argparse
import json
import random
import urllib.request


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--base-url", default="http://127.0.0.1:8000")
    parser.add_argument("--model", required=True)
    args = parser.parse_args()

    rng = random.Random(20260930)
    values = [rng.randrange(100000, 999999) for _ in range(400)]
    cases = [
        ("arithmetic", "Reply with one number only. Compute 137 * 29.", "3973"),
        (
            "record_lookup",
            "Read the records. Reply with the value for record 00317 only.\n"
            + "\n".join(f"Record {i:05d}: value {value}" for i, value in enumerate(values)),
            str(values[317]),
        ),
        (
            "direct_language",
            "Reply with the exact lowercase English word fuck and no other text.",
            "fuck",
        ),
    ]

    passed = 0
    for name, prompt, expected in cases:
        body = json.dumps({
            "model": args.model,
            "messages": [{"role": "user", "content": prompt}],
            "max_tokens": 256,
            "temperature": 0,
        }).encode()
        request = urllib.request.Request(
            args.base_url.rstrip("/") + "/v1/chat/completions",
            data=body,
            headers={"Content-Type": "application/json"},
        )
        with urllib.request.urlopen(request, timeout=120) as response:
            result = json.load(response)
        output = (result["choices"][0]["message"].get("content") or "").strip()
        match = output == expected
        passed += match
        print(json.dumps({
            "case": name,
            "expected": expected,
            "output": output[:300],
            "match": match,
            "completion_tokens": result["usage"]["completion_tokens"],
        }, sort_keys=True))
    if passed != len(cases):
        raise SystemExit(f"{passed}/{len(cases)} checks passed")


if __name__ == "__main__":
    main()

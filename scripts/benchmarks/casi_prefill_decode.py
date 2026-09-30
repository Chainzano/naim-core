#!/usr/bin/env python3
"""Measure one local OpenAI streaming request, including prefill and decode time."""

import argparse
import json
import time
import urllib.request


def read_vllm_phase_seconds(base_url, model):
    metrics_url = base_url.rstrip("/") + "/metrics"
    with urllib.request.urlopen(metrics_url, timeout=10) as response:
        metrics = response.read().decode()
    result = {}
    for phase in ("prefill", "decode"):
        prefix = f"vllm:request_{phase}_time_seconds_sum{{"
        result[phase] = sum(
            float(line.rsplit(" ", 1)[1])
            for line in metrics.splitlines()
            if line.startswith(prefix) and f'model_name="{model}"' in line
        )
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--base-url", default="http://127.0.0.1:8000")
    parser.add_argument("--model", required=True)
    parser.add_argument("--repeat-lines", type=int, required=True)
    parser.add_argument("--max-tokens", type=int, default=128)
    args = parser.parse_args()
    if args.repeat_lines <= 0 or args.max_tokens <= 0:
        parser.error("repeat-lines and max-tokens must be positive")

    prompt = "Read the records and then write a numbered list of 200 short facts.\n" + "\n".join(
        f"Record {number:05d}: the verified value is {number * 17 % 9973}; "
        "state one short observation about this record."
        for number in range(args.repeat_lines)
    )
    body = json.dumps({
        "model": args.model,
        "messages": [{"role": "user", "content": prompt}],
        "max_tokens": args.max_tokens,
        "temperature": 0,
        "stream": True,
        "stream_options": {"include_usage": True},
    }).encode()
    request = urllib.request.Request(
        args.base_url.rstrip("/") + "/v1/chat/completions",
        data=body,
        headers={"Content-Type": "application/json"},
    )
    phase_before = read_vllm_phase_seconds(args.base_url, args.model)
    start = time.monotonic()
    first_token = None
    usage = None
    output_parts = 0
    with urllib.request.urlopen(request, timeout=300) as response:
        for raw in response:
            if not raw.startswith(b"data: "):
                continue
            data = raw[6:].strip()
            if data == b"[DONE]":
                break
            event = json.loads(data)
            if event.get("usage"):
                usage = event["usage"]
            for choice in event.get("choices", []):
                delta = choice.get("delta") or {}
                if any(delta.get(key) for key in ("content", "reasoning", "reasoning_content")):
                    if first_token is None:
                        first_token = time.monotonic()
                    output_parts += 1
    end = time.monotonic()
    phase_after = read_vllm_phase_seconds(args.base_url, args.model)
    if first_token is None or not usage:
        raise RuntimeError("stream omitted first token or final usage")
    prompt_tokens = usage["prompt_tokens"]
    completion_tokens = usage["completion_tokens"]
    prefill_seconds = first_token - start
    decode_seconds = end - first_token
    measured_prefill = phase_after["prefill"] - phase_before["prefill"]
    measured_decode = phase_after["decode"] - phase_before["decode"]
    print(json.dumps({
        "model": args.model,
        "repeat_lines": args.repeat_lines,
        "prompt_tokens": prompt_tokens,
        "completion_tokens": completion_tokens,
        "first_token_seconds": round(prefill_seconds, 4),
        "end_to_end_seconds": round(end - start, 4),
        "prefill_tokens_per_second_estimate": round(prompt_tokens / prefill_seconds, 2),
        "decode_tokens_per_second_estimate": round(completion_tokens / decode_seconds, 2),
        "vllm_prefill_seconds": round(measured_prefill, 4),
        "vllm_decode_seconds": round(measured_decode, 4),
        "vllm_prefill_tokens_per_second": (
            round(prompt_tokens / measured_prefill, 2) if measured_prefill > 0 else None
        ),
        "vllm_decode_tokens_per_second": (
            round(completion_tokens / measured_decode, 2) if measured_decode > 0 else None
        ),
        "stream_chunks": output_parts,
    }, sort_keys=True))


if __name__ == "__main__":
    main()

"""Check supplied context against an existing model through an isolated runtime.

This uses the installed inference endpoint. It does not replace services or load
a different model. Docker and the supplied snapshot/library paths are trusted
operator inputs. The runtime executes the image artifact. Only the supplied
control snapshot is mounted. No binary or host runtime library is mounted.
"""
import argparse
import hashlib
import json
import secrets
import socket
import subprocess
import time
import urllib.request
from pathlib import Path


def completion(base, token, payload):
    request = urllib.request.Request(base + "/v1/chat/completions",
                                     data=json.dumps(payload).encode(),
                                     headers={"Content-Type": "application/json",
                                              "x-naim-interaction-direct-proxy-token": token})
    start = time.monotonic()
    first, text, done, reason, mode = None, "", False, None, None
    calls = {}
    with urllib.request.urlopen(request, timeout=90) as response:
        mode = response.headers.get("x-naim-context-mode")
        for raw in response:
            line = raw.decode().strip()
            if not line.startswith("data:"):
                continue
            data = line[5:].strip()
            if data == "[DONE]":
                done = True
                break
            for choice in json.loads(data).get("choices", []):
                if choice.get("finish_reason") is not None:
                    reason = choice["finish_reason"]
                delta = choice.get("delta", {})
                content = delta.get("content")
                if content:
                    if first is None:
                        first = time.monotonic() - start
                    text += content
                for fragment in delta.get("tool_calls", []):
                    index = fragment["index"]
                    target = calls.setdefault(index, {"id": "", "type": "function",
                                                       "function": {"name": "", "arguments": ""}})
                    if fragment.get("id"):
                        target["id"] += fragment["id"]
                    for field in ["name", "arguments"]:
                        target["function"][field] += fragment.get("function", {}).get(field, "")
    return {"answer": text, "done": done, "firstTextSeconds": first,
            "totalSeconds": time.monotonic() - start, "finishReason": reason,
            "contextMode": mode, "toolCalls": [calls[index] for index in sorted(calls)]}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--control-snapshot", type=Path, required=True)
    parser.add_argument("--upstream", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--receipt", type=Path, required=True)
    parser.add_argument("--native-tools", action="store_true")
    args = parser.parse_args()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", args.port))
        args.port = probe.getsockname()[1]
    name = "naim-context-check-" + secrets.token_hex(6)
    token = secrets.token_hex(32)
    command = ["docker", "run", "-d", "--name", name,
               "--label", "io.naim.sentinel.observe=false",
               "--label", "io.naim.sentinel.synthetic=true",
               "--network", "host", "--read-only", "--tmpfs", "/tmp", "--tmpfs", "/check"]
    command += ["--mount", f"type=bind,src={args.control_snapshot.resolve(strict=True)},dst=/control/desired-state.v2.json,readonly"]
    environment = {
        "NAIM_PLANE_NAME": "provided-context-check",
        "NAIM_CONTROL_ROOT": "/control",
        "NAIM_INTERACTION_RUNTIME_STATUS_PATH": "/check/status.json",
        "NAIM_INTERACTION_LISTEN_HOST": "127.0.0.1",
        "NAIM_INTERACTION_PORT": str(args.port),
        "NAIM_INTERACTION_UPSTREAM_BASE": args.upstream,
        "NAIM_INTERACTION_DIRECT_PROXY_TOKEN": token,
        "NAIM_CONTROLLER_URL": "",
    }
    for key, value in environment.items():
        command += ["-e", key + "=" + value]
    command += ["--entrypoint", "/runtime/bin/naim-interactiond", args.image]
    result = {"source": args.source, "image": args.image,
              "binarySha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(),
              "hostLibraryMounts": False, "hostBinaryMount": False,
              "isolatedRuntime": True, "status": "failed"}
    created = False
    try:
        artifact = subprocess.run(
            ["docker", "run", "--rm", "--network", "none", "--read-only",
             "--entrypoint", "sha256sum", args.image, "/runtime/bin/naim-interactiond"],
            check=True, capture_output=True, text=True).stdout.split()[0]
        if artifact != result["binarySha256"]:
            raise RuntimeError("The image artifact differs from the verified native binary")
        launch = subprocess.run(command, capture_output=True, text=True)
        if launch.returncode:
            # Do not include the private proxy token from the command vector.
            raise RuntimeError("Isolated runtime launch failed: " + launch.stderr[-1024:])
        created = True
        base = f"http://127.0.0.1:{args.port}"
        for _ in range(50):
            try:
                with urllib.request.urlopen(base + "/health", timeout=1) as response:
                    if response.status == 200:
                        break
            except OSError:
                time.sleep(.1)
        else:
            raise RuntimeError("The isolated runtime did not become ready")
        payload = {"context_mode": "provided_only", "store": False,
                   "auto_skills": False, "web_lookup_disabled": True,
                   "stream": True, "max_tokens": 128, "messages": [
                       {"role": "system", "content": "Answer the supplied user request."},
                       {"role": "user", "content": "Calculate 7+5. Return only the number."}]}
        started = time.monotonic()
        expected = "12"
        if args.native_tools:
            payload["messages"][0]["content"] = "Use calculate for the requested arithmetic. After its result, return only the number."
            payload["messages"][1]["content"] = "Multiply 17 by 23 with calculate."
            payload["tools"] = [{"type": "function", "function": {
                "name": "calculate", "description": "Multiply two supplied integers.",
                "parameters": {"type": "object", "properties": {"a": {"type": "integer"}, "b": {"type": "integer"}},
                               "required": ["a", "b"], "additionalProperties": False}}}]
            payload["tool_choice"] = {"type": "function", "function": {"name": "calculate"}}
            payload["parallel_tool_calls"] = True
            first = completion(base, token, payload)
            result["nativeToolTurn"] = first
            if first["contextMode"] != "provided_only" or not first["done"] or first["finishReason"] != "tool_calls" or len(first["toolCalls"]) != 1:
                raise RuntimeError("The native function turn did not complete through provided-only mode")
            call = first["toolCalls"][0]
            arguments = json.loads(call["function"]["arguments"])
            if not call["id"] or call["function"]["name"] != "calculate" or sorted(arguments) != ["a", "b"] or not all(type(value) is int for value in arguments.values()) or sorted(arguments.values()) != [17, 23]:
                raise RuntimeError("The native function identity or arguments are invalid")
            payload["messages"] += [{"role": "assistant", "content": first["answer"] or None, "tool_calls": [call]},
                                     {"role": "tool", "tool_call_id": call["id"], "content": str(arguments["a"] * arguments["b"])}]
            payload["tool_choice"] = "auto"
            expected = "391"
        final_offset = time.monotonic() - started
        result.update(completion(base, token, payload))
        result["totalSeconds"] = time.monotonic() - started
        if result["firstTextSeconds"] is not None:
            result["firstTextSeconds"] += final_offset
        if result["contextMode"] != "provided_only" or result["answer"].strip() != expected or not result["done"] or result["toolCalls"] or result["finishReason"] != "stop":
            raise RuntimeError("The real model check did not meet its answer contract")
        result["status"] = "passed"
    except Exception as error:
        result["error"] = str(error)
        if created:
            result["runtimeLog"] = subprocess.run(
                ["docker", "logs", name], capture_output=True, text=True).stdout[-8192:]
        raise
    finally:
        if created:
            subprocess.run(["docker", "rm", "-f", name], check=True, stdout=subprocess.DEVNULL)
        args.receipt.parent.mkdir(parents=True, exist_ok=True)
        args.receipt.write_text(json.dumps(result, indent=2) + "\n")
        print(json.dumps({key: value for key, value in result.items() if key != "runtimeLog"}))


if __name__ == "__main__":
    main()

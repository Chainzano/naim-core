"""Check supplied context against an existing model through an isolated runtime.

This uses the installed inference endpoint. It does not replace services or load
a different model. Docker and the supplied snapshot/library paths are trusted
operator inputs. The runtime mounts the snapshot and candidate binary read-only.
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--image", required=True)
    parser.add_argument("--control-snapshot", type=Path, required=True)
    parser.add_argument("--upstream", required=True)
    parser.add_argument("--source", required=True)
    parser.add_argument("--port", type=int, required=True)
    parser.add_argument("--receipt", type=Path, required=True)
    parser.add_argument("--runtime-library", type=Path, action="append", default=[])
    args = parser.parse_args()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", args.port))
    name = "naim-context-check-" + secrets.token_hex(6)
    token = secrets.token_hex(32)
    command = ["docker", "run", "-d", "--name", name,
               "--label", "io.naim.sentinel.observe=false",
               "--label", "io.naim.sentinel.synthetic=true",
               "--network", "host", "--read-only", "--tmpfs", "/tmp", "--tmpfs", "/check"]
    for source, target in [(args.binary, "/candidate/naim-interactiond"),
                           (args.control_snapshot, "/control/desired-state.v2.json")]:
        command += ["--mount", f"type=bind,src={source.resolve(strict=True)},dst={target},readonly"]
    for library in args.runtime_library:
        command += ["--mount", f"type=bind,src={library.resolve(strict=True)},dst=/candidate/lib/{library.name},readonly"]
    environment = {
        "NAIM_PLANE_NAME": "provided-context-check",
        "NAIM_CONTROL_ROOT": "/control",
        "NAIM_INTERACTION_RUNTIME_STATUS_PATH": "/check/status.json",
        "NAIM_INTERACTION_LISTEN_HOST": "127.0.0.1",
        "NAIM_INTERACTION_PORT": str(args.port),
        "NAIM_INTERACTION_UPSTREAM_BASE": args.upstream,
        "NAIM_INTERACTION_DIRECT_PROXY_TOKEN": token,
        "LD_LIBRARY_PATH": "/candidate/lib",
    }
    for key, value in environment.items():
        command += ["-e", key + "=" + value]
    command += ["--entrypoint", "/candidate/naim-interactiond", args.image]
    result = {"source": args.source, "image": args.image,
              "binarySha256": hashlib.sha256(args.binary.read_bytes()).hexdigest(),
              "runtimeLibraries": [str(x) for x in args.runtime_library],
              "isolatedRuntime": True, "status": "failed"}
    created = False
    try:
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
        request = urllib.request.Request(base + "/v1/chat/completions",
                                         data=json.dumps(payload).encode(),
                                         headers={"Content-Type": "application/json",
                                                  "x-naim-interaction-direct-proxy-token": token})
        start = time.monotonic()
        first, text, done = None, "", False
        with urllib.request.urlopen(request, timeout=90) as response:
            result["contextMode"] = response.headers.get("x-naim-context-mode")
            for raw in response:
                line = raw.decode().strip()
                if not line.startswith("data:"):
                    continue
                data = line[5:].strip()
                if data == "[DONE]":
                    done = True
                    break
                for choice in json.loads(data).get("choices", []):
                    content = choice.get("delta", {}).get("content")
                    if content:
                        if first is None:
                            first = time.monotonic() - start
                        text += content
        result.update(answer=text, done=done, firstTextSeconds=first,
                      totalSeconds=time.monotonic() - start)
        if result["contextMode"] != "provided_only" or text.strip() != "12" or not done:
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

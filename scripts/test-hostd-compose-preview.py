#!/usr/bin/env python3
"""Check a hostd preview against a quiescent database copy and Docker Compose."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--hostd", required=True)
    parser.add_argument("--db", required=True)
    parser.add_argument("--node", required=True)
    parser.add_argument("--storage-root", required=True)
    parser.add_argument("--runtime-root", required=True)
    args = parser.parse_args()
    database = Path(args.db)
    original = digest(database)
    runtime = Path(args.runtime_root)
    assert runtime.is_absolute() and runtime.resolve(strict=True) == runtime
    command = [args.hostd, "render-state-compose", "--node", args.node,
               "--db", args.db, "--storage-root", args.storage_root,
               "--runtime-root", args.runtime_root]
    rendered = subprocess.run(command, capture_output=True, check=True)
    decoded = subprocess.run(["docker", "compose", "-f", "-", "config", "--format", "json"],
                             input=rendered.stdout, capture_output=True, check=True)
    compose = json.loads(decoded.stdout)
    models = []
    rebased = []
    for service in compose["services"].values():
        labels = service.get("labels", {})
        if labels.get("naim.role") not in ("infer", "worker", "voice-maker"):
            continue
        if labels.get("io.naim.voice-maker-component") == "gateway":
            continue
        assert service.get("read_only") is True
        assert service.get("cap_drop") == ["ALL"]
        assert set(service.get("networks", {})) in ({"inference-model"}, {"voice-model"})
        models.append(service)
        for volume in service.get("volumes", []):
            source = volume.get("source", "")
            if source.startswith(str(runtime) + "/"):
                rebased.append(source)
    assert models and rebased, "Preview lost isolated models or hostd path rebasing"
    assert digest(database) == original, "Preview changed the Controller database"
    wrong = list(command)
    wrong[wrong.index("--node") + 1] = "missing-preview-node"
    assert subprocess.run(wrong, capture_output=True).returncode != 0
    with tempfile.TemporaryDirectory() as temporary:
        missing = Path(temporary) / "missing.sqlite"
        wrong = list(command)
        wrong[wrong.index("--db") + 1] = str(missing)
        assert subprocess.run(wrong, capture_output=True).returncode != 0
        assert not missing.exists(), "Preview created a missing database"
    assert digest(database) == original
    print("Hostd compose preview: isolated models, rebased mounts, unchanged database "
          "and missing node/database refusal PASS")


if __name__ == "__main__":
    main()

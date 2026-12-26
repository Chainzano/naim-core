#!/usr/bin/env python3
"""Pin approved flat safetensors model files for NAIM export."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import tempfile

MANIFEST = ".naim-bundle.json"
FILE_NAME = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,254}\Z")
SUFFIXES = {".json", ".txt", ".model", ".tiktoken", ".vocab", ".bpe", ".jinja",
            ".safetensors", ".spm"}


def prepare(model, files):
    if model.resolve() != model.absolute() or not model.is_dir():
        raise ValueError("use a regular model directory with a canonical path")
    records = []
    for name in sorted(files):
        if not FILE_NAME.fullmatch(name) or Path(name).suffix not in SUFFIXES:
            raise ValueError(f"unsupported file name: {name}")
        path = model / name
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, "rb") as stream:
            info = os.fstat(fd)
            if not stat.S_ISREG(info.st_mode):
                raise ValueError(f"only regular files can be exported: {name}")
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        after = path.lstat()
        if (info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns) != (
            after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns
        ):
            raise ValueError(f"file changed while hashing: {name}")
        records.append(dict(name=name, sha256=digest, size_bytes=info.st_size))
    if (len(files) > 1024 or len(set(files)) != len(files) or "config.json" not in files
            or not any(name.endswith(".safetensors") for name in files)):
        raise ValueError("select config.json and safetensors weights, at most 1024 unique files")
    names = {name for name in files if name.endswith(".safetensors")}
    index_name = "model.safetensors.index.json"
    if len(names) > 1 and index_name not in files:
        raise ValueError(f"multiple shards require {index_name}")
    if index_name in files:
        index = model / index_name
        if index.stat().st_size > 16 * 1024 * 1024:
            raise ValueError("the safetensors index is too large")
        mapping = json.loads(index.read_bytes()).get("weight_map")
        if (not isinstance(mapping, dict) or not mapping
                or any(not name or not isinstance(shard, str) or shard not in names
                       for name, shard in mapping.items()) or set(mapping.values()) != names):
            raise ValueError("weight_map must name exactly the selected safetensors files")
    manifest = json.dumps(dict(files=records, version=1), separators=(",", ":"), sort_keys=True).encode()
    if len(manifest) > 1024 * 1024:
        raise ValueError("manifest is too large")
    with tempfile.NamedTemporaryFile(dir=model, prefix=f"{MANIFEST}.", delete=False) as output:
        staged = Path(output.name)
        try:
            output.write(manifest)
            output.close()
            staged.chmod(0o644)
            staged.replace(model / MANIFEST)
        finally:
            staged.unlink(missing_ok=True)
    print(hashlib.sha256(manifest).hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("--file", action="append", dest="files", help="explicit file name, repeatable")
    args = parser.parse_args()
    files = args.files or [file.name for file in args.model.iterdir() if file.suffix in SUFFIXES]
    prepare(args.model, files)

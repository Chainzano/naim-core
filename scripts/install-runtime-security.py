#!/usr/bin/env python3
"""Install the fixed host boundary helpers; optionally prepare one local voice key."""
import argparse
import importlib.util
import os
from pathlib import Path
import secrets
import stat
import re

ROOT = Path(__file__).resolve().parents[1]
# Root-owned programs that hostd runs: the model network boundary and the
# cgroup delegation of skill-runner containers.
PROGRAMS = {
    Path("/usr/lib/naim/security/runtime-network.py"): "scripts/naim-runtime-network.py",
    Path("/usr/lib/naim/security/skill-runner-cgroup.py"): "scripts/naim-skill-runner-cgroup.py",
}
KNOWLEDGE_KEY = Path("/etc/naim/knowledge-vault/active/token")


def prepare_knowledge_key(path=KNOWLEDGE_KEY, *, uid=0, anchor=Path("/")):
    """Create one private operator key; never replace an existing key."""
    if os.geteuid() != uid:
        raise ValueError("Knowledge key installation requires the local operator")
    relative = Path(path).relative_to(anchor)
    if not relative.parts or any(part in (".", "..") for part in relative.parts):
        raise ValueError("Knowledge key needs an exact operator path")
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC
    directory = os.open(anchor, flags)
    try:
        for part in (None, *relative.parts[:-1]):
            if part is not None:
                try:
                    os.mkdir(part, 0o700, dir_fd=directory)
                except FileExistsError:
                    pass
                child = os.open(part, flags, dir_fd=directory)
                os.close(directory)
                directory = child
            state = os.fstat(directory)
            if state.st_uid != uid or state.st_mode & 0o022:
                raise ValueError("Knowledge key parents must be operator controlled")
        try:
            file = os.open(relative.name, os.O_WRONLY | os.O_CREAT | os.O_EXCL |
                           os.O_NOFOLLOW | os.O_CLOEXEC, 0o600, dir_fd=directory)
        except FileExistsError:
            file = os.open(relative.name, os.O_RDONLY | os.O_NOFOLLOW |
                           os.O_NONBLOCK | os.O_CLOEXEC, dir_fd=directory)
            with os.fdopen(file, "rb") as stream:
                state = os.fstat(stream.fileno())
                if (not stat.S_ISREG(state.st_mode) or state.st_uid != uid or
                        state.st_mode & 0o077 or state.st_nlink != 1 or state.st_size > 4097):
                    raise ValueError("Knowledge key must be a private operator file")
                token = stream.read(4098)
                if token.endswith(b"\n"):
                    token = token[:-1]
                if token.endswith(b"\r"):
                    token = token[:-1]
                if not re.fullmatch(rb"[A-Za-z0-9_+/=-]{32,4096}", token):
                    raise ValueError("Knowledge key has an invalid format")
        else:
            with os.fdopen(file, "wb") as stream:
                stream.write(secrets.token_urlsafe(48).encode("ascii") + b"\n")
                stream.flush()
                os.fsync(stream.fileno())
        os.fsync(directory)
    finally:
        os.close(directory)


def install_program(program, source_path):
    if os.geteuid() != 0:
        raise ValueError("Runtime boundary installation requires the local operator")
    source = (ROOT / source_path).read_bytes()
    directory = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in program.parent.parts[1:]:
            try:
                os.mkdir(part, 0o755, dir_fd=directory)
            except FileExistsError:
                pass
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                            dir_fd=directory)
            state = os.fstat(child)
            if state.st_uid != 0 or state.st_mode & 0o022:
                os.close(child)
                raise ValueError("Runtime boundary program directories must be operator controlled")
            os.close(directory)
            directory = child
        name = ".pending-" + secrets.token_hex(16)
        file = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                       0o600, dir_fd=directory)
        try:
            with os.fdopen(file, "wb") as output:
                output.write(source)
                output.flush()
                os.fchmod(output.fileno(), 0o755)
                os.fsync(output.fileno())
            os.replace(name, program.name, src_dir_fd=directory, dst_dir_fd=directory)
            os.fsync(directory)
        finally:
            try:
                os.unlink(name, dir_fd=directory)
            except FileNotFoundError:
                pass
    finally:
        os.close(directory)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--voice-plane")
    parser.add_argument("--rotate-voice-key", action="store_true")
    parser.add_argument("--knowledge-key", action="store_true")
    args = parser.parse_args()
    if args.rotate_voice_key and not args.voice_plane:
        parser.error("--rotate-voice-key requires --voice-plane")
    for program, source_path in PROGRAMS.items():
        install_program(program, source_path)
    if args.knowledge_key:
        prepare_knowledge_key()
    if args.voice_plane:
        spec = importlib.util.spec_from_file_location("voice_service_key", ROOT / "runtime/voice-maker/service_key.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        module.prepare_service_token(args.voice_plane, rotate=args.rotate_voice_key)
    print("runtime_boundary_ready=true")


if __name__ == "__main__":
    main()

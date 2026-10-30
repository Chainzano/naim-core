#!/usr/bin/env python3
"""Install the fixed host boundary helper; optionally prepare one local voice key."""
import argparse
import importlib.util
import os
from pathlib import Path
import secrets
import stat

ROOT = Path(__file__).resolve().parents[1]
PROGRAM = Path("/usr/lib/naim/security/runtime-network.py")


def install_program():
    if os.geteuid() != 0:
        raise ValueError("Runtime boundary installation requires the local operator")
    source = (ROOT / "scripts/naim-runtime-network.py").read_bytes()
    directory = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in PROGRAM.parent.parts[1:]:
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
            os.replace(name, PROGRAM.name, src_dir_fd=directory, dst_dir_fd=directory)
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
    args = parser.parse_args()
    if args.rotate_voice_key and not args.voice_plane:
        parser.error("--rotate-voice-key requires --voice-plane")
    install_program()
    if args.voice_plane:
        spec = importlib.util.spec_from_file_location("voice_service_key", ROOT / "runtime/voice-maker/service_key.py")
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        module.prepare_service_token(args.voice_plane, rotate=args.rotate_voice_key)
    print("runtime_boundary_ready=true")


if __name__ == "__main__":
    main()

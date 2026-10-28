"""Operator-owned plane key storage. This module imports no model packages."""
import fcntl
import os
from pathlib import Path
import secrets
import stat

KEY_ROOT = Path("/etc/naim/voice-maker")


def read_service_token(plane, path):
    if (not plane or any(value not in
            "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-" for value in plane) or
            path != str(KEY_ROOT / plane / "active" / "token")):
        raise ValueError("The Voice Maker key must match its trusted plane")
    parts = path.split("/")
    if not path.startswith("/") or any(part in ("", ".", "..") for part in parts[1:]):
        raise ValueError("A Voice Maker service token file is required")
    directory = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    try:
        for part in parts[1:-1]:
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                            dir_fd=directory)
            state = os.fstat(child)
            if state.st_uid != 0 or state.st_mode & 0o022:
                os.close(child)
                raise ValueError("Voice Maker token directories must be operator controlled")
            os.close(directory)
            directory = child
        file = os.open(parts[-1], os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK,
                       dir_fd=directory)
        with os.fdopen(file, "rb") as handle:
            state = os.fstat(handle.fileno())
            if (not stat.S_ISREG(state.st_mode) or state.st_uid != 0 or state.st_mode & 0o027 or
                    state.st_nlink != 1 or state.st_size > 4097):
                raise ValueError("Voice Maker token file must be private and operator controlled")
            token = handle.read(4098)
            if token.endswith(b"\n"):
                token = token[:-1]
            if token.endswith(b"\r"):
                token = token[:-1]
            if not 32 <= len(token) <= 4096 or any(value not in
                    b"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_+/=" for value in token):
                raise ValueError("Voice Maker service token is invalid")
            return token
    finally:
        os.close(directory)



def prepare_service_token(plane, rotate=False):
    if os.geteuid() != 0:
        raise ValueError("Voice Maker key preparation requires the local operator")
    if not plane or any(c not in "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-" for c in plane):
        raise ValueError("A trusted Voice Maker plane is required")
    path = KEY_ROOT / plane / "active" / "token"
    directory = os.open("/", os.O_RDONLY | os.O_DIRECTORY | os.O_CLOEXEC)
    lock = None
    try:
        for part in path.parent.parts[1:]:
            try:
                os.mkdir(part, 0o755, dir_fd=directory)
            except FileExistsError:
                pass
            child = os.open(part, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | os.O_CLOEXEC,
                            dir_fd=directory)
            state = os.fstat(child)
            if state.st_uid != 0 or state.st_mode & 0o022:
                os.close(child)
                raise ValueError("Voice Maker key directories must be operator controlled")
            os.close(directory)
            directory = child
        lock = os.open(".operator-lock", os.O_RDWR | os.O_CREAT | os.O_NOFOLLOW |
                       os.O_CLOEXEC | os.O_NONBLOCK, 0o600, dir_fd=directory)
        state = os.fstat(lock)
        if not stat.S_ISREG(state.st_mode) or state.st_uid != 0 or state.st_mode & 0o077:
            raise ValueError("Voice Maker key lock must be operator controlled")
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not rotate:
            try:
                file = os.open("token", os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK,
                               dir_fd=directory)
            except FileNotFoundError:
                file = None
            if file is not None:
                try:
                    read_service_token(plane, str(path))
                    os.fchown(directory, 0, 10002)
                    os.fchmod(directory, 0o750)
                    os.fchown(file, 0, 10002)
                    os.fchmod(file, 0o640)
                    os.fsync(file)
                    os.fsync(directory)
                finally:
                    os.close(file)
                return path
        os.fchown(directory, 0, 10002)
        os.fchmod(directory, 0o750)
        name = ".pending-" + secrets.token_hex(16)
        file = os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | os.O_CLOEXEC,
                       0o600, dir_fd=directory)
        try:
            with os.fdopen(file, "wb") as output:
                os.fchown(output.fileno(), 0, 10002)
                os.fchmod(output.fileno(), 0o640)
                output.write(secrets.token_urlsafe(48).encode("ascii") + b"\n")
                output.flush()
                os.fsync(output.fileno())
            os.replace(name, "token", src_dir_fd=directory, dst_dir_fd=directory)
            os.fsync(directory)
        finally:
            try:
                os.unlink(name, dir_fd=directory)
            except FileNotFoundError:
                pass
        read_service_token(plane, str(path))
        return path
    finally:
        if lock is not None:
            os.close(lock)
        os.close(directory)

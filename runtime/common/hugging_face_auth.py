#!/usr/bin/env python3
"""Validate a Hub token and save it in the service's persistent HF_HOME."""

import contextlib
import io
import json
import os
import pathlib
import signal
import sys


def main() -> int:
    os.umask(0o077)
    signal.alarm(45)
    home = os.environ.get("HF_HOME")
    if not home:
        return 2
    pathlib.Path(home).mkdir(parents=True, exist_ok=True)
    os.chmod(home, 0o700)
    token = sys.stdin.read(4097).strip()
    if len(token) > 4096 or not token.startswith("hf_"):
        return 2

    from huggingface_hub import HfApi, login

    account = HfApi().whoami(token=token)
    username = account.get("name")
    if not isinstance(username, str) or not username:
        return 2
    with contextlib.redirect_stdout(io.StringIO()):
        login(token=token, add_to_git_credential=False, skip_if_logged_in=False)
    os.chmod(pathlib.Path(home) / "token", 0o600)
    stored_tokens = pathlib.Path(home) / "stored_tokens"
    if stored_tokens.exists():
        os.chmod(stored_tokens, 0o600)
    status_path = pathlib.Path(home) / "naim-auth-status.json"
    temporary_path = status_path.with_suffix(".tmp")
    temporary_path.write_text(json.dumps({"username": username}) + "\n")
    temporary_path.replace(status_path)
    print(json.dumps({"username": username}))
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except Exception:
        # Authentication errors must not copy a credential into service logs.
        raise SystemExit(1)

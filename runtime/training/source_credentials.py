"""Read a node-sealed source profile from its private read-only mount."""
import json
import os
from pathlib import Path, PurePosixPath
import stat


def load(parameters):
    selected = parameters.get("credential_profile", "")
    if not selected: return None
    path = os.environ.get("NAIM_TRAINING_CREDENTIALS_FILE")
    if not path: raise ValueError("The worker did not supply the selected source credential.")
    file = Path(path)
    if not file.is_file() or file.is_symlink() or stat.S_IMODE(file.stat().st_mode) & 0o077:
        raise ValueError("The source credential needs a private regular file.")
    if file.stat().st_size > 65536: raise ValueError("The source credential file is too large.")
    profile = json.loads(file.read_text(encoding="utf-8"))
    if profile["id"] != selected or profile["kind"] != parameters["source_type"]:
        raise ValueError("The supplied credential does not match this source profile.")
    source, scope = parameters["source"], profile["source_scope"]
    if source != scope and not (scope.endswith("/") and source.startswith(scope)):
        raise ValueError("The source is outside the selected credential scope.")
    if ".." in PurePosixPath(source).parts:
        raise ValueError("The source must not contain parent path segments.")
    if parameters.get("endpoint_url") and parameters["endpoint_url"] != profile["endpoint_url"]:
        raise ValueError("Use the endpoint configured in this source profile.")
    return profile

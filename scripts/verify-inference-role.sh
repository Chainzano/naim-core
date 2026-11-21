#!/usr/bin/env bash
set -euo pipefail
image="${1:?image required}"
kind="${2:?infer or vllm required}"
shift 2
case "${kind}" in infer|vllm) ;; *) echo 'error: expected infer or vllm' >&2; exit 2 ;; esac
docker_cmd=("$@")
if [[ ${#docker_cmd[@]} -eq 0 ]]; then docker_cmd=(docker); fi

"${docker_cmd[@]}" run --rm -i --runtime runc --network none \
  --user 10004:10004 --read-only --cap-drop ALL \
  --security-opt no-new-privileges:true \
  --tmpfs /tmp:rw,nosuid,nodev,mode=1777 \
  --tmpfs /naim/private:rw,nosuid,nodev,uid=10004,gid=10004,mode=0700 \
  --env HOME=/naim/private --env XDG_CACHE_HOME=/naim/private/.cache \
  --entrypoint python3 "${image}" - "${kind}" <<'PY'
import contextlib
import getpass
import grp
import io
import json
import os
from pathlib import Path
import pwd
import runpy
import stat
import sys
import tempfile

def verify_runtime_files(runtime):
    """Read the shipped inputs as the model role, including every parent."""
    for tree in (runtime / "infer", runtime / "bin/runtime-libs"):
        def on_error(error):
            raise error
        assert tree.is_dir() and os.access(tree, os.R_OK | os.X_OK), str(tree)
        for directory, directories, files in os.walk(tree, onerror=on_error):
            assert os.access(directory, os.R_OK | os.X_OK), directory
            for name in directories:
                path = Path(directory) / name
                assert os.access(path, os.R_OK | os.X_OK), str(path)
            for name in files:
                with (Path(directory) / name).open("rb") as source:
                    source.read(1)
    for path in (runtime / "infer/entrypoint.sh", runtime / "infer/inferctl.sh",
                 runtime / "bin/naim-inferctl"):
        assert os.access(path, os.R_OK | os.X_OK), str(path)
    with (runtime / "infer/runtime-profiles.json").open() as source:
        profiles = json.load(source)
    assert isinstance(profiles.get("profiles"), dict) and profiles["profiles"]


kind = sys.argv[1]
assert os.getuid() == 10004 and os.getgid() == 10004, "incorrect model role"
account = pwd.getpwuid(10004)
assert account.pw_name == "naim-infer-model" and account.pw_gid == 10004
assert account.pw_dir == "/naim/private" and account.pw_shell == "/usr/sbin/nologin"
assert grp.getgrgid(10004).gr_name == "naim-infer-model"
# Do not let an inherited username hide a missing passwd entry.
for name in ("LOGNAME", "USER", "LNAME", "USERNAME"):
    os.environ.pop(name, None)
assert getpass.getuser() == account.pw_name
assert os.statvfs("/").f_flag & os.ST_RDONLY, "model root must be read-only"
home = Path.home()
assert home == Path("/naim/private")
state = home.stat()
assert state.st_uid == 10004 and state.st_gid == 10004 and stat.S_IMODE(state.st_mode) == 0o700
private_tmp = home / "tmp"
private_tmp.mkdir(mode=0o700)
os.environ["TMPDIR"] = str(private_tmp)
tempfile.tempdir = None
with tempfile.TemporaryFile(dir=private_tmp) as probe:
    probe.write(b"private-cache-probe")

verify_runtime_files(Path("/runtime"))

if kind == "vllm":
    # This import exposed the missing passwd role before help could execute.
    import torch
    from torch._inductor.runtime.cache_dir_utils import default_cache_dir
    cache = Path(default_cache_dir())
    assert cache.is_relative_to(home), "Torch cache escaped the private root"
    cache.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryFile(dir=cache) as probe:
        probe.write(b"torch-cache-probe")
    # The dependency image records the package versions of its backend.
    contract = Path("/runtime/validation/naim_vllm_runtime_contract.args")
    sys.argv = ["/runtime/validation/naim_vllm_runtime_contract.py",
                *contract.read_text(encoding="utf-8").split()]
    runpy.run_path(sys.argv[0], run_name="__main__")
    # The existing parser-only contract selects CPU; no model or GPU is used.
    output = io.StringIO()
    sys.argv = ["api_server", "--help"]
    with contextlib.redirect_stdout(output), contextlib.redirect_stderr(output):
        try:
            runpy.run_module("vllm.entrypoints.openai.api_server", run_name="__main__")
        except SystemExit as result:
            assert result.code in (None, 0), "vLLM help failed"
        else:
            raise AssertionError("vLLM help did not exit")
    help_text = output.getvalue()
    assert "--kv-cache-dtype" in help_text and "turboquant_k8v4" in help_text
print(json.dumps({"inference_role": "passed", "kind": kind, "uid": os.getuid(),
                  "read_only_root": True, "private_cache": True,
                  "shipped_runtime_readable": True,
                  "torch_and_turboquant_help": kind == "vllm"}))
PY

"""Retain small reader snapshots while Trainer keeps bounded resume checkpoints."""
import errno
import json
import os
from pathlib import Path
import shutil

from progress import atomic_json
from executor_sdk import checksum


def copy_candidate(source, target):
    """Share immutable snapshot weights; keep writable metadata separate."""
    if Path(source).name == "model.safetensors":
        try:
            os.link(source, target)
            return target
        except OSError as error:
            if error.errno != errno.EXDEV:
                raise
    return shutil.copyfile(source, target)


def save_candidate(model, root, step):
    from safetensors.torch import save_file
    target = Path(root) / "reader-candidates" / ("step-" + str(step))
    target.mkdir(parents=True, exist_ok=True)
    state = {key:value.detach().cpu().contiguous() for key,value in model.state_dict().items() if not key.startswith("encoder.")}
    if not state: raise ValueError("the frozen reader has no candidate tensors")
    temporary = target / "model.safetensors.partial"
    save_file(state, temporary)
    path = target / "model.safetensors"
    temporary.replace(path)
    entry = {"step":int(step), "path":str(path), "sha256":checksum(path), "resumable":False}
    atomic_json(target / "candidate.json", entry)
    return entry


def saved_candidates(root):
    return sorted((json.loads(path.read_text()) for path in (Path(root) / "reader-candidates").glob("step-*/candidate.json")), key=lambda item:item["step"])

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
    if Path(source).name in {"model.safetensors", "baseline.safetensors"}:
        try:
            os.link(source, target)
            return target
        except OSError as error:
            if error.errno != errno.EXDEV:
                raise
    return shutil.copyfile(source, target)


def save_candidate(model, root, step, limit=31):
    if not isinstance(limit, int) or isinstance(limit, bool) or not 1 <= limit <= 31:
        raise ValueError("retain from 1 to 31 reader snapshots")
    from safetensors.torch import save_file
    target = Path(root) / "reader-candidates" / ("step-" + str(step))
    initial_slots = int(step == 0 or (target.parent / "step-0" / "candidate.json").is_file())
    if initial_slots and limit < 2:
        raise ValueError("retain capacity for the initial reader and a trained candidate")
    target.mkdir(parents=True, exist_ok=True)
    state = {key:value.detach().cpu().contiguous() for key,value in model.state_dict().items() if not key.startswith("encoder.")}
    if not state: raise ValueError("the frozen reader has no candidate tensors")
    temporary = target / "model.safetensors.partial"
    save_file(state, temporary)
    path = target / "model.safetensors"
    temporary.replace(path)
    entry = {"step":int(step), "path":str(path), "sha256":checksum(path), "resumable":False}
    atomic_json(target / "candidate.json", entry)
    trained = [item for item in saved_candidates(root) if item["step"] > 0]
    excess = len(trained) + initial_slots - limit
    for item in trained[:max(0, excess)]:
        shutil.rmtree(target.parent / ("step-" + str(item["step"])))
    return entry


def saved_candidates(root):
    return sorted((json.loads(path.read_text()) for path in (Path(root) / "reader-candidates").glob("step-*/candidate.json")), key=lambda item:item["step"])

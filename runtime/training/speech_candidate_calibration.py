"""Compare saved reader checkpoints after the same development calibration."""
import copy
import json
from pathlib import Path
import shutil

from progress import Progress, atomic_json


class CandidateProgress(Progress):
    """Keep the full progress interface within the parent execution budget.

    Inherited helpers call this instance's emit method, so file verification
    and download events retain the candidate label. Only the outer action
    publishes a final report and charges its execution to the budget.
    """
    def __init__(self, parent, label):
        self.parent, self.label, self.reported = parent, label, None

    def __getattr__(self, name):
        return getattr(self.parent, name)

    def should_stop(self): return self.parent.should_stop()
    def emit(self, kind, **values): self.parent.emit(kind, candidate=self.label, **values)
    def report(self, status, **values): self.reported = {"status":status, **values}


def run_job(job, progress):
    from speech_calibration import run_job as calibrate
    from speech_checkpoint import restore
    from speech_dataset import digest
    root = Path(job["output_root"])
    config = job["training_config"]
    candidates = [{"label":"exported", "path":job["base_model_path"]}]
    candidates.extend(config.get("calibration_checkpoints", []))
    if len(candidates) > int(config.get("max_checkpoint_candidates", 32)):
        raise ValueError("the saved checkpoint count exceeds the declared candidate limit")
    from calibration_resume import identity, load, save
    from speech_checkpoint import copy_model_files
    resume_identity = identity(job)
    prior = load(config.get("calibration_resume_root") or root, resume_identity, progress)
    if len(prior) > len(candidates):
        raise ValueError("saved candidate count exceeds this comparison")
    results = []
    for index, candidate in enumerate(candidates):
        if progress.should_stop():
            progress.report("stopped", complete=False, candidate_results=results)
            return
        label = candidate["label"]
        candidate_root = root / "candidates" / str(index)
        candidate_root.mkdir(parents=True, exist_ok=True)
        if index < len(prior):
            saved = prior[index]
            if saved["label"] != label or saved["step"] != candidate.get("step"):
                raise ValueError("saved candidates have a different order")
            target = candidate_root / "calibrated/asr"
            if Path(saved["artifact_path"]).resolve() != target.resolve():
                copy_model_files(Path(saved["artifact_path"]), target, progress)
            saved["artifact_path"] = str(target)
            saved["report"]["artifact_path"] = str(target)
            results.append(saved)
            save(root, resume_identity, results)
            progress.emit("events", phase="candidate-reused", candidate=label)
            continue
        source = candidate["path"]
        if "step" in candidate:
            expected = candidate.get("expected_sha256")
            if expected and digest(Path(source)) != expected:
                raise ValueError("saved reader checkpoint checksum changed before calibration")
            restore_job = {**job, "output_root":str(candidate_root / "restored"),
                "training_config":{**config, "gpu_ids":[], "checkpoint_path":source,
                    "checkpoint_step":candidate["step"], "checkpoint_source_job_id":candidate["job_id"], "link_frozen_encoder":True}}
            restored = CandidateProgress(progress, label)
            restore(restore_job, restored)
            if not restored.reported or restored.reported["status"] != "completed":
                progress.report("stopped", complete=False, candidate_results=results)
                return
            source = restored.reported["artifact_path"]
        local = {**job, "output_root":str(candidate_root / "calibrated"), "base_model_path":source,
                 "training_config":{**config, "link_frozen_encoder":True}}
        Path(local["output_root"]).mkdir(parents=True, exist_ok=True)
        measured = CandidateProgress(progress, label)
        calibrate(local, measured)
        report = measured.reported
        if not report or report["status"] != "completed" or not report.get("complete"):
            progress.report("stopped", complete=False, candidate_results=results)
            return
        results.append({"label":label, "step":candidate.get("step"), "source_sha256":digest(Path(source) / "reader.safetensors"),
            "eligible":report["calibration"]["eligible"], "hard_wer":report["evaluation"]["hard_wer"],
            "artifact_path":report["artifact_path"], "report":report})
        # Keep per-checkpoint readers and scores. Store one frozen encoder in
        # the final package; no hard-link entries enter the publication archive.
        shutil.rmtree(Path(report["artifact_path"]) / "audio_encoder")
        if (candidate_root / "restored").exists(): shutil.rmtree(candidate_root / "restored")
        save(root, resume_identity, results)
        atomic_json(root / "checkpoint-candidates.json", {"complete":False, "candidates":results})
    eligible = [candidate for candidate in results if candidate["eligible"]]
    selected = min(eligible or results, key=lambda candidate: (candidate["hard_wer"], candidate["label"]))
    target = root / "asr"
    copy_model_files(Path(selected["artifact_path"]), target, progress)
    copy_model_files(Path(job["base_model_path"]) / "audio_encoder", target / "audio_encoder", progress)
    if digest(target / "reader.safetensors") != selected["source_sha256"]:
        raise ValueError("the selected reader changed during export")
    provenance = {"policy":"post_calibration", "selected":{key:value for key,value in selected.items() if key != "report"},
                  "candidates":[{key:value for key,value in row.items() if key != "report"} for row in results], "complete":True}
    atomic_json(target / "provenance/checkpoint-comparison.json", provenance)
    atomic_json(root / "checkpoint-candidates.json", provenance)
    progress.report("completed", **{key:value for key,value in selected["report"].items() if key not in {"status", "artifact_path", "model_size_bytes"}},
        artifact_path=str(target), model_size_bytes=sum(path.stat().st_size for path in target.rglob("*") if path.is_file()),
        source_checkpoint=provenance["selected"],
        checkpoint_comparison={"complete":True, "count":len(results), "selected_step":selected["step"], "policy":"post_calibration",
            "candidates":[{key:value for key,value in row.items() if key in {"label","step","source_sha256","eligible","hard_wer"}} for row in results]})

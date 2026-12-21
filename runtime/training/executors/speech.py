"""Expose the tested Gemma audio reader through the shared executor protocol."""
from collections import Counter
import json
import os
from pathlib import Path

from executor_sdk import artifact, checksum, request, result
from executors.framework_support import FrameworkProgress, checked_input, cuda, evaluation, model_output
from progress import atomic_json
from reader_candidates import copy_candidate


def export_reader_snapshots(root, candidates, model_id, job_id):
    snapshots = Path(root) / "snapshots"
    snapshots.mkdir()
    entries = []
    for row in candidates:
        target = snapshots / ("step-" + str(row["step"])) / "model.safetensors"
        target.parent.mkdir()
        if checksum(row["path"]) != row["sha256"]:
            raise ValueError("reader snapshot changed before export")
        copy_candidate(row["path"], target)
        entries.append({"step": row["step"], "path": target.relative_to(snapshots).as_posix(), "sha256": row["sha256"]})
    atomic_json(snapshots / "index.json", entries)
    # Preserved candidates can have identical tensors in several continuations.
    # Bind their model and producer to payload bytes as well as descriptor fields.
    atomic_json(snapshots / "origin.json", {"source_model_id": model_id, "source_job_id": job_id})
    return artifact("checkpoint", snapshots, format="speech-reader-snapshots-v1",
                    source_model_id=model_id, source_job_id=job_id)


def native_job(value, data, model, *, selected_splits=None):
    """Create small local record views; audio remains in the checked dataset."""
    root = Path(value["output_root"]); views = root / "record-views"; views.mkdir(parents=True, exist_ok=True)
    source_root = Path(data["path"])
    sources = json.loads((source_root / "sources.json").read_text())["sources"] if data.get("format") == "naim-speech-mixture-v1" else []
    bindings = data.get("dependency_bindings", {})
    source_specs = {}
    for source in sources:
        name = source["name"]
        selected = bindings.get(source.get("dependency_key", name))
        reference = source["dataset_artifact"]
        marker = selected.get("native_manifest_sha256") if selected else None
        if selected and marker is None:
            marker = checksum(Path(selected["path"]) / "dataset-version.json")
        if not selected or marker != reference["manifest_sha256"]:
            raise ValueError("prepare the checked native source dependency: " + name)
        source_specs[name] = {**{key: source[key] for key in ["name", "dataset_artifact", "sampling_weight", "vocabulary", "splits"] if key in source},
                              "dataset_root": selected["path"]}
    groups, training_groups, subsets = set(), Counter(), set()
    names = list(dict.fromkeys(selected_splits if selected_splits is not None else
                               ["train", "validation", "test", *data.get("splits", {})]))
    for split in names:
        from artifact_transfer import safe_relative
        if len(safe_relative(split + ".jsonl").parts) != 1:
            raise ValueError("speech split names must stay inside the dataset")
        path = source_root / (split + ".jsonl")
        if not path.exists(): continue
        with path.open(encoding="utf-8") as reader, (views / (split + ".jsonl")).open("w", encoding="utf-8") as writer:
            for line in reader:
                if not line.strip(): continue
                row = json.loads(line)
                name = str(row.get("dataset_source_name") or row.get("source") or "source")
                if source_specs and name not in source_specs:
                    raise ValueError("speech record refers to an unknown mixture source")
                groups.add(name); row["dataset_source_name"] = name
                if split == "train": training_groups[name] += 1
                if split == "validation": subsets.add(row.get("subset", "validation"))
                writer.write(json.dumps(row, ensure_ascii=False, allow_nan=False) + "\n")
    config = dict(value["parameters"])
    config["retain_initial_reader"] = (value.get("recovery_input") or {}).get("mode") == "weights_only"
    if value.get("previous_output_root") and value["operation"] == "calibrate":
        config["calibration_resume_root"] = str(Path(value["previous_output_root"]) / "native")
    config.update({"dataset_root": str(source_root), "dataset_version": data["sha256"],
                   "validation_source": str(views / "validation.jsonl"),
                   "word_vocabulary_source": str(source_root / "words.json"),
                   "gpu_ids": value["resources"]["gpu_ids"], "training_image": value["resources"]["image"],
                   "dataset_sources": [source_specs.get(name, {"name": name, "dataset_root": str(source_root), "sampling_weight": 1}) for name in sorted(groups)],
                   "sampling_sources": [{"name": name, "sampling_weight": source_specs.get(name, {}).get("sampling_weight", 1)} for name in sorted(training_groups)]})
    if not config.get("selection_subsets"): config["selection_subsets"] = sorted(subsets)
    saved_path = Path(model["path"]) / "asr-config.json"
    if config.get("decoder") == "saved" and not saved_path.is_file():
        raise ValueError("saved decoder selection requires a complete speech reader")
    if saved_path.is_file():
        saved = json.loads((Path(model["path"]) / "asr-config.json").read_text())
        if config.get("decoder") == "saved":
            if config.get("reader_initialization", "full") != "full":
                raise ValueError("saved decoder selection requires full reader initialization")
            config["decoder"] = saved["decoder"]
        body_only = config.get("reader_initialization", "full") == "body"
        from speech_word_correction import continue_rank
        continue_rank(config, saved)
        for key in ["decoder", "reader_hidden_size", "reader_layers", "reader_attention_heads", "reader_intermediate_size", "reader_position_kernel", "audio_feature_layer"]:
            if key == "decoder" and body_only and config.get("decoder") == "subword":
                continue
            if key in config and key in saved and config[key] != saved[key]:
                raise ValueError(f"saved reader uses {key}={saved[key]}; use matching settings or a base encoder")
        config["initial_reader_path"] = model["path"]
        if not body_only:
            config["vocabulary_root"] = model["path"]
        if not body_only and config.get("vocabulary_policy", "preserve") != "extend" and (Path(model["path"]) / "words.json").exists():
            config["word_vocabulary_source"] = str(Path(model["path"]) / "words.json")
    cache_artifacts = []
    for key, items in value["inputs"].items():
        if key.startswith("features"):
            checked_input(value, key)
            for item in items if isinstance(items, list) else [items]:
                if item.get("format") == "gemma-audio-feature-set-v1":
                    if item.get("dataset_id") != data["sha256"]:
                        raise ValueError("audio feature set belongs to different data")
                    bindings = item["dependency_bindings"]
                    if bindings["dataset"]["sha256"] != data["sha256"]:
                        raise ValueError("audio feature set target binding changed")
                    config.setdefault("feature_cache_paths", []).extend(
                        child["path"] for name, child in sorted(bindings.items()) if name.startswith("cache-"))
                    cache_artifacts.extend(child for name, child in sorted(bindings.items()) if name.startswith("cache-"))
                    feature_set = json.loads((Path(item["path"]) / "feature-set.json").read_text())
                    config.setdefault("source_config_documents", []).extend(feature_set.get("source_config_documents", []))
                    continue
                meta = json.loads((Path(item["path"]) / "feature-cache.json").read_text())
                if not meta.get("complete"): raise ValueError("audio feature cache is incomplete")
                if item.get("dataset_id") != data["sha256"]: raise ValueError("audio cache belongs to different data")
                config.setdefault("feature_cache_paths", []).append(item["path"])
                cache_artifacts.append(item)
    # The artifact check above covers these same payloads. Prepare the native
    # manifest receipt before launching CUDA workers; do not hash all shards
    # again under a different version key after the process group starts.
    from input_verification import verify_files
    import hashlib
    for item in cache_artifacts:
        cache_root = Path(item["path"])
        manifest = (cache_root / "feature-cache.json").read_bytes()
        verify_files(cache_root, json.loads(manifest)["files"], hashlib.sha256(manifest).hexdigest(),
                     FrameworkProgress(value), verified_version=item["sha256"])
    split = config.get("split", "train")
    if value["operation"] == "calibrate": split = "validation"
    return {"job_id": value["job_id"], "assignment_id": value["assignment_id"],
            "output_root": str(root / "native"), "base_model_path": model["path"],
            "dataset_source": str(views / (split + ".jsonl")), "method": config.get("method", "ctc_head"),
            "runner_profile": "hf-audio-ctc", "training_config": config}


def prepare(value):
    data = checked_input(value, "dataset"); source = checked_input(value, "model")
    job = native_job(value, data, source)
    if value["operation"] == "train":
        from speech_retention import options
        weight, _, _ = options(value["parameters"])
        if weight:
            if not job["training_config"].get("initial_reader_path") or value["parameters"].get("reader_initialization", "full") != "full":
                raise ValueError("reference retention requires full saved-reader initialization")
            if "retention_reference" not in value["inputs"]:
                raise ValueError("connect the saved reference reader for reference retention")
            reference = checked_input(value, "retention_reference")
            job["training_config"].update(reference_retention_path=reference["path"], reference_retention_sha256=reference["sha256"])
        from speech_teacher import teacher_weight
        if teacher_weight(value["parameters"]):
            if "teacher_targets" not in value["inputs"]:
                raise ValueError("connect checked training teacher targets before enabling their loss")
            targets = checked_input(value, "teacher_targets")
            job["training_config"].update(teacher_targets_path=targets["path"], teacher_targets_sha256=targets["sha256"])
        from speech_feature_transfer import options as feature_options
        if feature_options(value["parameters"])[0]:
            if "teacher_features" not in value["inputs"]:
                raise ValueError("connect checked acoustic teacher features before enabling their loss")
            features = checked_input(value, "teacher_features")
            if features.get("dataset_id") != data["sha256"]:
                raise ValueError("acoustic teacher features belong to a different training dataset")
            from input_verification import verify_files
            path = Path(features["path"])
            meta_path = path / "teacher-features.json"
            verify_files(path, json.loads(meta_path.read_text())["files"], checksum(meta_path),
                         FrameworkProgress(value), verified_version=features["sha256"])
            job["training_config"].update(teacher_feature_path=features["path"], teacher_feature_sha256=features["sha256"])
    if value["operation"] == "train" and value["parameters"].get("vocabulary_policy") == "extend":
        if "vocabulary_model" not in value["inputs"]:
            raise ValueError("connect the full base text encoder to extend the saved word dictionary")
        job["training_config"]["prototype_model_path"] = checked_input(value, "vocabulary_model")["path"]
    if value["operation"] == "train" and "word_dictionary" in value["inputs"]:
        from speech_word_dictionary import bind
        bind(value, job)
    return job


def execute(value, job):
    data, source = value["inputs"]["dataset"], value["inputs"]["model"]
    Path(job["output_root"]).mkdir(parents=True, exist_ok=True)
    progress = FrameworkProgress(value)
    operation = value["operation"]
    if operation == "train":
        if job["method"] != "ctc_head" and job["training_config"].get("feature_cache_paths"):
            raise ValueError("audio encoder training requires raw audio; remove the frozen feature cache connection")
        from audio_ctc import train
        from speech_training_checkpoint import SpeechTrainingCheckpoint
        recovery = SpeechTrainingCheckpoint(value)
        if recovery.resume_path:
            job["training_config"]["resume_from_checkpoint"] = recovery.resume_path
        train(job, progress, recovery=recovery)
    elif operation == "features":
        from speech_cache import build
        build(job, progress)
    elif operation == "calibrate":
        from speech_candidate_calibration import run_job
        candidates = checked_input(value, "checkpoints") if "checkpoints" in value["inputs"] else None
        job["training_config"]["calibration_checkpoints"] = []
        if candidates:
            if candidates.get("source_model_id") != source["sha256"]:
                raise ValueError("reader snapshots belong to different model weights")
            for row in json.loads((Path(candidates["path"]) / "index.json").read_text()):
                from artifact_transfer import safe_relative
                path = Path(candidates["path"]) / safe_relative(row["path"])
                if checksum(path) != row["sha256"]: raise ValueError("reader snapshot changed")
                job["training_config"]["calibration_checkpoints"].append({"label": "step-" + str(row["step"]),
                    "step": row["step"], "path": str(path), "expected_sha256": row["sha256"], "job_id": candidates["source_job_id"]})
        if "baseline" in value["inputs"]:
            baseline = value["inputs"]["baseline"]
            if baseline.get("dataset_manifest_sha256") != data["sha256"]:
                raise ValueError("calibration baseline uses different development data")
            job["training_config"]["baseline_evaluation"] = baseline["original_evaluation"] if "original_evaluation" in baseline else baseline["evaluation"]
        run_job(job, progress)
    elif operation == "evaluate":
        from benchmark_asr import run_job
        # Development subset names must not filter a held-out test.
        job["training_config"].pop("selection_subsets", None)
        run_job(job, progress)
    else:
        raise ValueError("unsupported speech operation")
    if progress.rank != 0:
        return
    report = progress.reported
    if not report or report["status"] not in {"completed", "stopped"}: raise InterruptedError("speech operation did not complete")
    if operation == "calibrate" and not report.get("complete"):
        raise InterruptedError("Speech calibration stopped before all candidates completed; resume its saved checks.")
    root = Path(value["output_root"])
    if operation == "features":
        if not report.get("complete"): raise ValueError("speech features are incomplete")
        result({"features": artifact("cache", job["output_root"], format="gemma-audio-features-v1", dataset_id=data["sha256"])})
    elif operation == "evaluate":
        import jiwer
        measured = json.loads((Path(job["output_root"]) / "evaluation.json").read_text())
        if not measured.get("complete"): raise ValueError("speech evaluation is incomplete")
        rows = measured.pop("records")
        measured["wer"] = jiwer.wer([row["reference"] for row in rows], [row["hypothesis"] for row in rows])
        measured["rows"] = len(rows)
        metadata = {key: report[key] for key in ["quantization", "model_size_bytes", "precision", "hardware",
                    "process_peak_rss_bytes", "load_and_warmup_seconds"] if key in report}
        output = evaluation(value, source, data, value["parameters"].get("split", "test"), measured,
                            passed=True, load_verified=True, **metadata)
        outputs = {"report": output}
        import shutil
        predictions = root / "predictions"
        predictions.mkdir()
        shutil.copyfile(Path(job["output_root"]) / "evaluation.json", predictions / "evaluation.json")
        atomic_json(predictions / "identity.json", {"candidate_id": source["sha256"],
            "dataset_manifest_sha256": data["sha256"], "split": value["parameters"].get("split", "test")})
        outputs["predictions"] = artifact("dataset", predictions, format="speech-predictions-v1", complete=True)
        if "baseline" in value["inputs"]:
            from speech_quality import compare
            outputs["comparison"] = compare(value["inputs"]["baseline"], output)
        result(outputs)
    else:
        import torch
        metadata = {key: report[key] for key in ["calibration", "evaluation", "original_evaluation",
                    "checkpoint_comparison", "quantization", "training_data_quality",
                    "stop_reason", "step", "stop_detail", "model_selection"] if key in report}
        metadata["device_memory_bytes"] = torch.cuda.get_device_properties(torch.cuda.current_device()).total_memory
        if operation == "train":
            world = int(os.environ.get("WORLD_SIZE", "1"))
            metadata["training_parallelism"] = {"backend": "torch_ddp" if world > 1 else "single_gpu",
                                                "world_size": world,
                                                "gpu_count": len(value["resources"]["gpu_ids"])}
        output = model_output(value, report["artifact_path"], "stt", "gemma-audio-reader-v1", complete=True,
                              requires_calibration=report.get("requires_calibration", False),
                              dataset_manifest_sha256=data["sha256"], split="validation", **metadata)
        if operation == "train":
            outputs = {"model": output, "checkpoints": export_reader_snapshots(
                root, report.get("reader_candidates", []) if job["method"] == "ctc_head" else [], output["sha256"], value["job_id"])}
            if report.get("training_checkpoint"): outputs["checkpoint"] = report["training_checkpoint"]
            result(outputs)
        else:
            result({"model": output})


def main():
    from distributed_execution import launch, process_group
    value = request()
    count = len(value["resources"]["gpu_ids"])
    world = int(os.environ.get("WORLD_SIZE", "1"))
    if world > 1 and world != count:
        raise ValueError("distributed workers do not match the allocated GPUs")
    prepared = Path(value["output_root"]) / "prepared-speech-job.json"
    if count > 1:
        if value["operation"] != "train":
            raise ValueError("this speech operation requires one selected GPU")
        if world == 1:
            # Check and prepare shared files once, before any collective waits.
            # All workers then read the same complete, private assignment view.
            atomic_json(prepared, {"job_id": value["job_id"], "assignment_id": value["assignment_id"],
                                   "job": prepare(value)})
            launch("executors.speech", count)
            return
        saved = json.loads(prepared.read_text())
        if (saved["job_id"], saved["assignment_id"]) != (value["job_id"], value["assignment_id"]):
            raise ValueError("prepared speech inputs belong to another assignment")
        job = saved["job"]
    else:
        job = prepare(value)
    device = cuda(value)
    with process_group(device, value.get("execution_deadline_monotonic")):
        execute(value, job)


if __name__ == "__main__":
    main()

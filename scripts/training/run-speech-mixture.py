#!/usr/bin/env python3
"""Run a bounded source mixture through NAIM Training and its standard controls."""
import argparse
import json
import runpy
import time
import urllib.error
from pathlib import Path

Cycle = runpy.run_path(str(Path(__file__).with_name("run-speech-cycle.py")))["Cycle"]


class MixtureCycle(Cycle):
    def gate(self, payload):
        name = "distributed-control"
        identifier = self.create(name, payload)
        for phase in ["stop", "resume"]:
            if phase in self.state.get("gate", {}):
                continue
            if phase == "resume":
                current = self.request("jobs/" + identifier)["job"]
                if current["status"] == "stopped" and current.get("result", {}).get("step", 0) <= self.state["gate"]["stop"]["step"]:
                    self.request(f"jobs/{identifier}/resume", {})
            previous = self.state.get("gate", {}).get("stop", {}).get("step", 0)
            while True:
                try:
                    job = self.request("jobs/" + identifier)["job"]
                except (urllib.error.URLError, TimeoutError):
                    time.sleep(60)
                    continue
                if job["status"] in {"failed", "completed"}:
                    raise RuntimeError(job.get("error_message") or "distributed control failed")
                if job["status"] == "stopped":
                    break
                measured = self.metrics(identifier)
                if job["status"] in {"queued", "running"} and measured.get("step", 0) > previous + 1:
                    self.request(f"jobs/{identifier}/stop", {})
                time.sleep(60)
            final = self.wait(name, identifier, allow_stopped=True)
            result = final["result"]
            if result.get("world_size") != 2 or result.get("step", 0) <= previous:
                raise RuntimeError("distributed control did not advance both-rank training")
            if not any(checkpoint["resumable"] for checkpoint in result.get("checkpoints", [])):
                raise RuntimeError("distributed control did not save optimizer state")
            self.state.setdefault("gate", {})[phase] = result
            self.save()
        return self.state["gate"]

    def run(self):
        c = self.config
        root = c["work_root"].rstrip("/")
        shared = {"training_image": c["runtime_image"], "gpu_budget_path": root + "/gpu-budget.jsonl",
                  "gpu_budget_hours": c["gpu_budget_hours"], "gpu_budget_shutdown_seconds": c["shutdown_gpu_hours"] * 3600,
                  "min_free_disk_bytes": 100 * 1024 ** 3,
                  "storage_publication": {"node_name": c["storage_node"], "relative_root": c["storage_output_root"]},
                  "base_model_revision": c["base_model_revision"], "seed": 42}
        def compute(method, output, source, config, base=None):
            return {"method": method, "runner_profile": "hf-audio-ctc", "dataset_format": "speech_jsonl",
                    "node_name": c["training_node"], "base_model_path": base or c["base_model_path"],
                    "dataset_source": source, "output_root": output, "output_name": c["run_prefix"] + " · " + method,
                    "training_config": {**shared, **config}}
        storage_sources, local_sources, caches = [], [], []
        for source in c["sources"]:
            name = source["name"]
            result = self.wait("dataset-" + name, source["dataset_job_id"])["result"]
            if not result["inspection"]["valid"] or result["dataset_artifact"]["storage_node_name"] != c["storage_node"]:
                raise RuntimeError("source version is invalid: " + name)
            reference = {"name": name, "dataset_artifact": result["dataset_artifact"],
                         "sampling_weight": source["sampling_weight"], "vocabulary": source.get("vocabulary", False),
                         "splits": source.get("splits", ["train", "validation", "test"])}
            storage_sources.append({**reference, "dataset_root": result["dataset_path"]})
            local_sources.append({**reference, "dataset_root": source.get("dataset_root", root + "/dataset-cache/" + name + "/prepared")})
        version = c["mixture_version"]
        storage_root = c["storage_dataset_root"].rstrip("/") + "/" + version
        mixture = self.submit("mixture", {"method": "dataset_prepare", "runner_profile": "speech-data", "dataset_format": "speech_jsonl",
            "node_name": c["storage_node"], "base_model_path": storage_root, "dataset_source": storage_root,
            "output_root": storage_root, "output_name": version,
            "training_config": {"training_image": c["runtime_image"], "gpu_ids": [], "dataset_recipe": {
                "type": "mixture", "version": version, "sources": storage_sources, "training": c["reader_config"]}}})["result"]
        for source, local in zip(c["sources"], local_sources):
            name = source["name"]
            cache = source.get("feature_cache_path", source.get("feature_cache_output", root + "/features/" + name))
            if not source.get("feature_cache_path"):
                used = self.spent_hours()
                remaining = c["feature_gpu_hours"] - used
                if remaining <= .05 and self.state["steps"].get("features-" + name, {}).get("status") != "completed":
                    raise RuntimeError("feature allocation exhausted")
                feature = self.submit("features-" + name, compute("ctc_cache", cache, local["dataset_root"] + "/train.jsonl", {
                    "gpu_ids": c["gpu_ids"], "max_runtime_seconds": max(1, int(remaining * 3600 / len(c["gpu_ids"])) - 60),
                    "dataset_root": str(Path(local["dataset_root"]).parent), "dataset_artifact": local["dataset_artifact"],
                    "validation_source": "validation.jsonl", "vocabulary_root": c["vocabulary_root"],
                    "decoder": "word_embeddings", "audio_feature_layer": "last_audio_layer", "feature_batch_size": 16}), True)
                if not feature["result"].get("complete"):
                    raise RuntimeError("source features are incomplete: " + name)
            caches.append(cache)
        mixed_cache = root + "/dataset-cache/mixture"
        reader_inputs = {"gpu_ids": c["gpu_ids"], "dataset_artifact": mixture["dataset_artifact"],
                         "dataset_root": mixed_cache, "validation_source": "validation.jsonl", "dataset_sources": local_sources,
                         "dataset_version": version, "feature_cache_paths": caches, "initial_reader_path": c["initial_reader_path"]}
        gate_config = {**c["reader_config"], **reader_inputs, "max_runtime_seconds": 600, "save_steps": 1000,
                       "logging_steps": 5, "periodic_validation_max_rows": 16, "selection_constraints": {},
                       "selection_baseline_constraints": [], "early_stopping_patience": 0}
        self.gate(compute("ctc_head", root + "/control-check", mixed_cache + "/prepared/train.jsonl", gate_config))
        budget_check = self.submit("budget-check", compute("ctc_head", root + "/budget-check", mixed_cache + "/prepared/train.jsonl", {
            **gate_config, "gpu_budget_hours": self.spent_hours() + .001, "gpu_budget_shutdown_seconds": 0}), True)
        if budget_check["result"].get("stop_reason") != "gpu_budget":
            raise RuntimeError("budget control did not stop the launch")
        reader = self.submit("reader", compute("ctc_head", root + "/reader", mixed_cache + "/prepared/train.jsonl", {
            **c["reader_config"], **reader_inputs, "max_runtime_seconds": int(c["reader_gpu_hours"] * 3600 / len(c["gpu_ids"]))}), True)
        if reader["result"].get("step", 0) <= 0:
            raise RuntimeError("reader has no optimization steps")
        package = reader["result"]["artifact_path"]
        for source in local_sources:
            for split in source["splits"]:
                if split in {"train", "validation"}:
                    continue
                check_cost = sum(result["elapsed_seconds"] * result["gpu_count"] / 3600 for result in self.state["gate"].values())
                check_cost += sum(value["result"]["elapsed_seconds"] * value["result"]["gpu_count"] / 3600
                                  for key, value in self.state["steps"].items() if (key.startswith("test-") or key == "budget-check") and value.get("result"))
                test_name = "test-" + source["name"] + "-" + split
                if check_cost >= c["evaluation_gpu_hours"] and self.state["steps"].get(test_name, {}).get("status") != "completed":
                    raise RuntimeError("buildhost evaluation allocation exhausted")
                self.submit("test-" + source["name"] + "-" + split, compute("ctc_evaluate", root + "/test-" + source["name"] + "-" + split,
                    source["dataset_root"] + "/" + split + ".jsonl", {"gpu_ids": c["gpu_ids"][:1],
                    "dataset_root": source["dataset_root"], "max_runtime_seconds": max(1, int((c["evaluation_gpu_hours"] - check_cost) * 3600))}, base=package))
        self.state.update(status="hpc-completed", gpu_hours=self.spent_hours(), package=package)
        self.save()
        print(json.dumps({"status": self.state["status"], "gpu_hours": self.state["gpu_hours"], "package": package}), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True)
    parser.add_argument("--credential-file", required=True)
    parser.add_argument("--state", required=True)
    args = parser.parse_args()
    cycle = MixtureCycle(json.loads(Path(args.config).read_text()), json.loads(Path(args.credential_file).read_text()), args.state)
    cycle.state["status"] = "running"
    cycle.save()
    try:
        cycle.run()
    except Exception as error:
        cycle.state.update(status="failed", error=str(error)); cycle.save()
        raise


if __name__ == "__main__":
    main()

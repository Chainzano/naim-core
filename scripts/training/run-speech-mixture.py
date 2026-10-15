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
    def ensure_run(self):
        c = self.config
        run_id = c.get("training_run_id", c["run_prefix"])
        stages = []
        def stage(key, label, job_id=None, **options):
            ids = c.get("stage_job_ids", {}).get(key, [job_id] if job_id else [])
            stages.append({"key": key, "label": label, "job_ids": ids, **options})
        for source in c["sources"]:
            stage("dataset-" + source["name"], "Prepare source · " + source["name"], source["dataset_job_id"],
                  reused=not source.get("owned_dataset", False))
        stage("mixture", "Build and verify the data mixture", self.job_id("mixture"))
        for source in c["sources"]:
            key = "features-" + source["name"]
            cached = bool(source.get("feature_cache_path"))
            identifier = source.get("feature_cache_job_id") if cached else self.job_id(key)
            if cached and not identifier:
                raise ValueError("a reused feature cache requires its NAIM job ID: " + source["name"])
            stage(key, "Audio features · " + source["name"], identifier, reused=cached and not source.get("owned_feature_cache", False))
        for key, label in [("distributed-control", "Check distributed stop and resume"),
                           ("budget-check", "Check the GPU budget limit"), ("reader", "Train and select the reader")]:
            stage(key, label, self.job_id(key), confirmation_required=True)
        for source in c["sources"]:
            for split in source.get("splits", ["train", "validation", "test"]):
                if split not in {"train", "validation"}:
                    key = "test-" + source["name"] + "-" + split
                    stage(key, "Evaluate · " + source["name"] + " · " + split, self.job_id(key))
        stage("device-validation", "gpu01 quality, latency and memory checks", manual=True)
        try:
            existing = self.request("runs/" + run_id)["run"]
            if [item["key"] for item in existing["stages"]] != [item["key"] for item in stages]:
                raise ValueError("saved run stages differ from the cycle plan")
        except urllib.error.HTTPError as error:
            if error.code != 404:
                raise
            self.request("runs", {"id": run_id, "output_name": c.get("run_name", c["run_prefix"]), "stages": stages})
        self.run_id = run_id
        self.state["training_run_id"] = self.run_id
        self.save()

    def check_control(self):
        if not getattr(self, "run_id", None):
            return
        waited = False
        while True:
            try:
                run = self.request("runs/" + self.run_id)["run"]
                if run["control"] == "running":
                    return waited
            except urllib.error.HTTPError as error:
                if error.code < 500 and error.code != 429:
                    raise
            except (urllib.error.URLError, TimeoutError):
                pass
            waited = True
            time.sleep(60)

    def existing_job(self, name):
        try:
            return self.request("jobs/" + self.job_id(name))["job"]
        except urllib.error.HTTPError as error:
            if error.code != 404:
                raise
            return None

    def finish_stage(self, key):
        if getattr(self, "run_id", None):
            self.request("runs/" + self.run_id + "/stages/" + key, {"status": "completed"}, method="PATCH")

    def gate(self, payload):
        name = "distributed-control"
        identifier = self.create(name, payload)
        for phase in ["stop", "resume"]:
            if phase in self.state.get("gate", {}):
                if self.state["gate"][phase].get("stop_reason") != "operator_stop":
                    raise RuntimeError("saved distributed control did not verify an operator stop")
                continue
            if phase == "resume":
                current = self.request("jobs/" + identifier)["job"]
                if current["status"] == "stopped" and current.get("result", {}).get("step", 0) <= self.state["gate"]["stop"]["step"]:
                    self.request(f"jobs/{identifier}/resume", {})
            previous = self.state.get("gate", {}).get("stop", {}).get("step", 0)
            while True:
                self.check_control()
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
            if result.get("stop_reason") != "operator_stop":
                raise RuntimeError("distributed control was not stopped by its operator command")
            if result.get("world_size") != 2 or result.get("step", 0) <= previous:
                raise RuntimeError("distributed control did not advance both-rank training")
            if not any(checkpoint["resumable"] for checkpoint in result.get("checkpoints", [])):
                raise RuntimeError("distributed control did not save optimizer state")
            self.state.setdefault("gate", {})[phase] = result
            self.save()
        self.finish_stage(name)
        return self.state["gate"]

    def run(self):
        self.ensure_run()
        self.check_control()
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
                existing = self.existing_job("features-" + name)
                used = self.spent_hours() if not existing else 0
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
        gate_payload = compute("ctc_head", root + "/control-check/" + self.job_id("distributed-control"), mixed_cache + "/prepared/train.jsonl", gate_config)
        gate_payload["training_config"]["max_runtime_seconds"] = int(c.get("control_check_runtime_seconds", 1800))
        # On restart, let an already submitted reader finish before any GPU control checks.
        # Earlier completed stages remain idempotent; this also avoids competing with its GPUs.
        reader_exists = self.existing_job("reader")
        if not reader_exists:
            self.gate(gate_payload)
        existing_budget_check = self.existing_job("budget-check")
        budget_limit = existing_budget_check["training_config"]["gpu_budget_hours"] if existing_budget_check else self.spent_hours() + .001
        budget_check = self.submit("budget-check", compute("ctc_head", root + "/budget-check", mixed_cache + "/prepared/train.jsonl", {
            **gate_config, "gpu_budget_hours": budget_limit, "gpu_budget_shutdown_seconds": 0}), True)
        if budget_check["result"].get("stop_reason") != "gpu_budget":
            raise RuntimeError("budget control did not stop the launch")
        self.finish_stage("budget-check")
        reader = self.submit("reader", compute("ctc_head", root + "/reader-attempts/" + self.job_id("reader"), mixed_cache + "/prepared/train.jsonl", {
            **c["reader_config"], **reader_inputs, "max_runtime_seconds": int(c["reader_gpu_hours"] * 3600 / len(c["gpu_ids"]))}), True)
        if reader["result"].get("step", 0) <= 0:
            raise RuntimeError("reader has no optimization steps")
        self.finish_stage("reader")
        self.gate(gate_payload)
        package = reader["result"]["artifact_path"]
        for source in local_sources:
            for split in source["splits"]:
                if split in {"train", "validation"}:
                    continue
                control_results = [self.state["gate"], *(entry["results"] for entry in self.state.get("gate_history", []))]
                check_cost = sum(result["elapsed_seconds"] * result["gpu_count"] / 3600
                                 for results in control_results for result in results.values())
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
    while True:
        try:
            cycle.run()
            break
        except Exception as error:
            cycle.state.update(status="failed", error=str(error)); cycle.save()
            if not getattr(cycle, "run_id", None):
                raise
            print(json.dumps({"status": "failed", "message": str(error)}), flush=True)
            cycle.request("runs/" + cycle.run_id + "/fail", {"message": str(error)})
            cycle.check_control()
            cycle.state.update(status="running", error=""); cycle.save()


if __name__ == "__main__":
    main()

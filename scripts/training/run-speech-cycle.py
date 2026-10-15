#!/usr/bin/env python3
"""Submit a bounded speech cycle through NAIM Training; no local model execution."""
import argparse
import hashlib
import json
import time
import urllib.error
import urllib.request
from pathlib import Path


class Cycle:
    def __init__(self, configuration, credential, state_path):
        self.config = configuration
        self.token = credential["token"]
        self.path = Path(state_path)
        self.state = json.loads(self.path.read_text()) if self.path.exists() else {"steps": {}, "cursors": {}}
        fingerprint = hashlib.sha256(json.dumps(configuration, sort_keys=True).encode()).hexdigest()
        if self.state.get("configuration_sha256", fingerprint) != fingerprint:
            raise ValueError("cycle configuration differs from the saved state")
        self.state["configuration_sha256"] = fingerprint

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        temporary = self.path.with_suffix(".tmp")
        temporary.write_text(json.dumps(self.state, indent=2))
        temporary.chmod(0o600)
        temporary.replace(self.path)

    def request(self, path, body=None, method=None):
        request = urllib.request.Request(self.config["controller_url"].rstrip("/") + "/api/v1/training/" + path,
            data=json.dumps(body).encode() if body is not None else None,
            headers={"Authorization": "Bearer " + self.token, "Content-Type": "application/json"}, method=method)
        with urllib.request.urlopen(request, timeout=60) as response:
            return json.load(response)

    def metrics(self, job_id):
        cursor = self.state["cursors"].get(job_id, 0)
        latest = dict(self.state.setdefault("latest_metrics", {}).get(job_id, {}))
        while True:
            response = self.request(f"jobs/{job_id}/metrics?limit=200&after={cursor}")
            rows = response.get("events", [])
            if not rows:
                break
            cursor = rows[-1]["sequence"]
            for row in rows:
                latest.update(row["payload"])
        self.state["cursors"][job_id] = cursor
        self.state["latest_metrics"][job_id] = latest
        return latest

    def check_control(self):
        """Subclasses can pause the cycle through a durable run control."""

    def wait(self, name, job_id, allow_stopped=False):
        previous, reported = None, 0
        while True:
            self.check_control()
            try:
                job = self.request("jobs/" + job_id)["job"]
            except (urllib.error.URLError, TimeoutError):
                time.sleep(60)
                continue
            if self.check_control():
                continue  # A parent stop/resume can replace the fetched attempt state.
            status = job["status"]
            self.state["steps"][name] = job
            if status != previous or time.monotonic() - reported >= 3600:
                print(json.dumps({"step": name, "job_id": job_id, "status": status,
                                  "ts": int(time.time()), "metrics": self.metrics(job_id)}), flush=True)
                reported, previous = time.monotonic(), status
                self.save()
            if status == "completed" or status == "stopped" and allow_stopped:
                self.save()
                return job
            if status in {"failed", "stopped"}:
                raise RuntimeError(f"{name}: {job.get('error_message') or status}")
            time.sleep(60)

    def job_id(self, name):
        return self.config.get("job_ids", {}).get(name, self.config["run_prefix"] + "-" + name)

    def create(self, name, payload):
        identifier = self.job_id(name)
        payload["id"] = identifier
        while True:
            self.check_control()
            try:
                self.request("jobs/" + identifier)
                return identifier
            except urllib.error.HTTPError as error:
                if error.code != 404:
                    raise
            try:
                self.request("jobs", payload)
                return identifier
            except urllib.error.HTTPError as error:
                if error.code != 409 or not self.check_control():
                    raise

    def submit(self, name, payload, allow_stopped=False):
        return self.wait(name, self.create(name, payload), allow_stopped)

    def spent_hours(self):
        total = 0
        ledger_total = 0
        jobs = self.request("jobs")["jobs"]
        budget = self.config["work_root"] + "/gpu-budget.jsonl"
        for item in jobs:
            if item.get("training_config", {}).get("gpu_budget_path") != budget:
                continue
            job = self.request("jobs/" + item["id"])["job"]
            result = job.get("result")
            if not result:
                raise RuntimeError("GPU accounting requires a final report for " + item["id"])
            total += result["elapsed_seconds"] * result["gpu_count"] / 3600
            ledger_total = max(ledger_total, result.get("gpu_budget_used_hours", 0))
        return max(total, ledger_total)

    def run(self):
        c = self.config
        dataset = self.wait("dataset", c["dataset_job_id"])["result"]
        fleurs = self.wait("fleurs", c["evaluation_dataset_job_id"])["result"]
        for prepared in [dataset, fleurs]:
            if not prepared["inspection"]["valid"] or prepared["dataset_artifact"]["storage_node_name"] != c["storage_node"]:
                raise RuntimeError("the selected storage dataset is not valid")
        root = c["work_root"].rstrip("/")
        cache = root + "/features"
        dataset_cache = root + "/dataset-cache/librispeech"
        shared = {"training_image": c["runtime_image"], "gpu_budget_path": root + "/gpu-budget.jsonl",
                  "gpu_budget_hours": c["gpu_budget_hours"], "gpu_budget_shutdown_seconds": 360,
                  "base_model_revision": c["base_model_revision"], "seed": 42,
                  "storage_publication": {"node_name": c["storage_node"], "relative_root": c["storage_output_root"]}}
        def job(method, output, source, configuration, base=None, profile="hf-audio-ctc"):
            return {"method": method, "runner_profile": profile,
                    "dataset_format": "punctuation_jsonl" if method == "punctuation_head" else "speech_jsonl",
                    "node_name": c["training_node"], "base_model_path": base or c["base_model_path"],
                    "dataset_source": source, "output_root": output,
                    "output_name": c["run_prefix"] + " · " + method,
                    "training_config": {**shared, **configuration}}
        feature = self.submit("features", job("ctc_cache", cache, dataset_cache + "/prepared/train.jsonl", {
            "gpu_ids": c["gpu_ids"], "max_runtime_seconds": int(c["feature_gpu_hours"] * 3600 / len(c["gpu_ids"])) - 180,
            "dataset_root": dataset_cache, "dataset_artifact": dataset["dataset_artifact"],
            "validation_source": "validation.jsonl", "word_vocabulary_source": "words.json",
            "decoder": "word_embeddings", "audio_feature_layer": "last_audio_layer", "feature_batch_size": 16}), True)
        if feature["result"]["training_audio_hours"] < c.get("minimum_training_hours", 100):
            raise RuntimeError("insufficient verified training features within the preparation budget")
        remaining = c["gpu_budget_hours"] - self.spent_hours() - c["punctuation_gpu_hours"] - c["evaluation_gpu_hours"] - 0.1
        if remaining <= 0:
            try:
                self.request("jobs/" + self.job_id("reader"))
            except urllib.error.HTTPError:
                raise RuntimeError("no GPU budget remains for the speech reader")
        reader = self.submit("reader", job("ctc_head", root + "/reader", cache + "/cached-train.jsonl", {
            "gpu_ids": c["gpu_ids"], "max_runtime_seconds": max(1, int(remaining * 3600 / len(c["gpu_ids"])) - 60),
            "dataset_root": dataset_cache + "/prepared", "dataset_version": dataset["dataset_artifact"]["version"],
            "validation_source": cache + "/cached-validation.jsonl", "feature_cache_path": cache,
            "vocabulary_root": cache + "/vocabulary", "decoder": "word_embeddings", "audio_feature_layer": "last_audio_layer",
            "reader_layers": 12, "reader_hidden_size": 768, "reader_attention_heads": 12, "reader_intermediate_size": 3072,
            "reader_position_kernel": 15, "reader_dropout": 0.1, "learning_rate": 0.0003, "warmup_steps": 0,
            "lr_scheduler_type": "reduce_lr_on_plateau", "lr_scheduler_kwargs": {"factor": 0.5, "patience": 2, "threshold": 0.001},
            "num_train_epochs": 1000, "per_device_train_batch_size": 2, "per_device_eval_batch_size": 1,
            "gradient_accumulation_steps": 4, "save_steps": 500, "logging_steps": 20,
            "save_total_limit": 2, "periodic_validation_max_rows": 512}), True)
        if reader["result"].get("step", 0) == 0:
            raise RuntimeError("the reader has no completed optimization step")
        package = reader["result"]["artifact_path"]
        punctuation = self.submit("punctuation", job("punctuation_head", root + "/punctuation",
            dataset_cache + "/prepared/punctuation.jsonl", {"gpu_ids": c["gpu_ids"][:1],
            "max_runtime_seconds": int(c["punctuation_gpu_hours"] * 3600) - 60,
            "dataset_root": dataset_cache + "/prepared", "vocabulary_root": package,
            "punctuation_source": dataset_cache + "/prepared/punctuation.jsonl", "num_train_epochs": 20,
            "per_device_train_batch_size": 64}, base=package, profile="hf-audio-punct"), True)
        package = punctuation["result"]["artifact_path"]
        self.submit("test-librispeech", job("ctc_evaluate", root + "/test-librispeech",
            dataset_cache + "/prepared/test.jsonl", {"gpu_ids": c["gpu_ids"][:1],
            "dataset_root": dataset_cache + "/prepared", "max_runtime_seconds": int(c["evaluation_gpu_hours"] * 3600)}, base=package))
        fleurs_cache = root + "/dataset-cache/fleurs"
        self.submit("test-fleurs", job("ctc_evaluate", root + "/test-fleurs", fleurs_cache + "/prepared/test.jsonl", {
            "gpu_ids": c["gpu_ids"][:1], "dataset_root": fleurs_cache, "dataset_artifact": fleurs["dataset_artifact"],
            "max_runtime_seconds": int(c["evaluation_gpu_hours"] * 3600)}, base=package))
        self.state["status"] = "completed"
        self.state["gpu_hours"] = self.spent_hours()
        self.save()
        print(json.dumps({"status": "completed", "gpu_hours": self.state["gpu_hours"], "package": package}), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--config", required=True)
    parser.add_argument("--credential-file", required=True)
    parser.add_argument("--state", required=True)
    args = parser.parse_args()
    cycle = Cycle(json.loads(Path(args.config).read_text()), json.loads(Path(args.credential_file).read_text()), args.state)
    cycle.state["status"] = "running"
    cycle.state.pop("error", None)
    cycle.save()
    try:
        cycle.run()
    except Exception as error:
        cycle.state["status"] = "failed"
        cycle.state["error"] = str(error)
        cycle.save()
        raise


if __name__ == "__main__":
    main()

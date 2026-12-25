"""CUDA policy training and independent episode checks with Stable Baselines3."""
from group_optimizer import rank_seed
import hashlib
import json
import os
from pathlib import Path
import time

from executor_sdk import emit, request, result, stopped
from executors.framework_support import checked_input, cuda, model_output
from progress import atomic_json


def main():
    import gymnasium as gym
    import numpy as np
    from stable_baselines3 import PPO
    from stable_baselines3.common.callbacks import BaseCallback
    value = request(); cuda(value)
    root = Path(value["output_root"])
    params = value["parameters"]
    if value["operation"] == "train":
        if params["max_steps"] % params["rollout_steps"] or params["rollout_steps"] % params["batch_size"]:
            raise ValueError("use a step limit divisible by rollout length, and a batch size that divides the rollout length")
        from ppo_checkpoint import PPOCheckpoint
        recovery = PPOCheckpoint(value)
        class CheckpointPPO(PPO):
            def _excluded_save_params(self):
                return super()._excluded_save_params() + ["_checkpoint_writer"]

            def train(self):
                super().train()
                if hasattr(self, "_checkpoint_writer"):
                    self._checkpoint_writer.save(self, force=self.num_timesteps >= params["max_steps"])

        model = recovery.load(CheckpointPPO)
        resuming = model is not None
        environment = model.get_env() if resuming else gym.make(params["environment"])
        if not resuming: environment.reset(seed=params["seed"])
        class Progress(BaseCallback):
            def _on_step(self):
                if self.num_timesteps % params["log_steps"] == 0:
                    emit("metrics", step=self.num_timesteps, **{key.replace("/", "_"): float(item) for key, item in self.model.logger.name_to_value.items() if isinstance(item, (int, float))})
                return not stopped()
        try:
            model = model or CheckpointPPO("MlpPolicy", environment, device="cuda:0", learning_rate=params["learning_rate"],
                        n_steps=params["rollout_steps"], batch_size=params["batch_size"],
                        seed=params["seed"], verbose=0)
            if not resuming:
                model.get_env().seed(rank_seed(params["seed"]))
            if model.device.type != "cuda":
                raise ValueError("PPO policy did not use CUDA")
            if not resuming and "model" in value["inputs"]:
                from io import BytesIO
                import torch
                from zipfile import ZipFile
                source = checked_input(value, "model")
                with ZipFile(Path(source["path"]) / "policy.zip") as package:
                    weights = torch.load(BytesIO(package.read("policy.pth")), map_location="cuda:0", weights_only=True)
                model.policy.load_state_dict(weights, strict=True)
            model._checkpoint_writer = recovery
            remaining = params["max_steps"] - model.num_timesteps
            if remaining < 0: raise ValueError("the PPO checkpoint exceeds the original transition limit")
            if remaining: model.learn(total_timesteps=remaining, callback=Progress(), reset_num_timesteps=not resuming)
            target = root / "model"; target.mkdir()
            model.save(target / "policy")
            atomic_json(target / "training.json", {"parameters": params, "environment": params["environment"],
                        "gymnasium_version": gym.__version__, "steps": model.num_timesteps, "device": "cuda:0"})
            outputs = {"model": model_output(value, target, "reinforcement_learning", "stable-baselines3-ppo-v1", quantization="none")}
            checkpoint = recovery.output()
            if checkpoint: outputs["checkpoint"] = checkpoint
            result(outputs)
        finally:
            environment.close()
    else:
        package = checked_input(value, "model")
        training = json.loads((Path(package["path"]) / "training.json").read_text())
        if training["gymnasium_version"] != gym.__version__:
            raise ValueError("evaluation needs the same environment runtime as training")
        first = params["seed"]
        if first <= training["parameters"]["seed"] < first + params["episodes"]:
            raise ValueError("evaluation episode seeds overlap the training seed")
        model = PPO.load(Path(package["path"]) / "policy.zip", device="cuda:0")
        if model.device.type != "cuda":
            raise ValueError("PPO loading did not use CUDA")
        environment = gym.make(training["environment"])
        scores, latencies = [], []
        try:
            for episode in range(params["episodes"]):
                if stopped(): raise InterruptedError("policy evaluation stopped")
                obs, _ = environment.reset(seed=params["seed"] + episode)
                score, ended = 0, False
                while not ended:
                    if stopped(): raise InterruptedError("policy evaluation stopped")
                    import torch
                    torch.cuda.synchronize(); started = time.perf_counter()
                    action, _ = model.predict(obs, deterministic=True)
                    torch.cuda.synchronize(); latencies.append(time.perf_counter() - started)
                    obs, reward, terminal, truncated, _ = environment.step(action)
                    score += float(reward); ended = terminal or truncated
                scores.append(score)
                emit("metrics", evaluated_episodes=len(scores), total_episodes=params["episodes"], mean_reward=float(np.mean(scores)))
        finally:
            environment.close()
        result({"report": {"evidence_version": 2, "node_name": os.environ.get("NAIM_EXECUTOR_NODE", ""),
                            "gpu_ids": value["resources"]["gpu_ids"],
                            "dataset_manifest_sha256": hashlib.sha256(json.dumps(
                                [training["environment"], gym.__version__, first, params["episodes"]]).encode()).hexdigest(),
                            "coverage": {"source_rows": params["episodes"], "evaluated_rows": len(scores),
                                         "sampled": False, "overlap_rows": 0},
                            "kind": "report", "complete": True, "passed": True, "load_verified": True,
                            "acceptance_eligible": not package.get("profile_only", False),
                            "candidate_id": package["sha256"], "split": params["split"], "environment": training["environment"],
                            "evaluation": {"episodes": len(scores), "mean_reward": float(np.mean(scores)),
                                           "reward_std": float(np.std(scores)), "latency_p50_seconds": float(np.median(latencies))}}})


if __name__ == "__main__":
    main()

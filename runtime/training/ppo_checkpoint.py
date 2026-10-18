"""Native PPO state at complete rollout boundaries for checked local environments."""
import json
from pathlib import Path
import random
import shutil

from progress import atomic_json
from checkpoint_catalog import write_catalog
from training_checkpoint import MARKER, capture_checkpoint, checked_checkpoint, context

FORMAT = "stable-baselines3-ppo-state-v2"
FRAMEWORK = "stable-baselines3-ppo"
RESTORES = ["weights", "optimizer", "scheduler", "random_state", "environment", "rollout", "global_step"]


def supports_environment(environment):
    from gymnasium.envs.classic_control.cartpole import CartPoleEnv
    from gymnasium.wrappers import OrderEnforcing, PassiveEnvChecker, TimeLimit
    from stable_baselines3.common.monitor import Monitor
    from stable_baselines3.common.vec_env import DummyVecEnv
    if type(environment) is not DummyVecEnv or environment.num_envs != 1:
        return False
    current = environment.envs[0]
    while type(current) in {Monitor, OrderEnforcing, PassiveEnvChecker, TimeLimit}:
        current = current.env
    return type(current) is CartPoleEnv


class PPOCheckpoint:
    def __init__(self, value):
        self.value = value
        self.catalog = Path(value["output_root"]) / "checkpoint-catalog.json"
        self.last_step = 0

    def save(self, model, force=False):
        if not supports_environment(model.get_env()): return
        if not model.rollout_buffer.full or model.num_timesteps < 1:
            raise ValueError("save PPO state only after a complete rollout and optimizer update")
        if not force and model.num_timesteps - self.last_step < self.value["parameters"]["checkpoint_steps"]:
            return
        import cloudpickle
        import gymnasium
        import numpy as np
        import stable_baselines3
        import torch
        root = Path(self.value["output_root"])
        target = root / ("checkpoint-" + str(model.num_timesteps))
        pending = root / (target.name + ".partial")
        pending.mkdir()
        model.save(pending / "policy")
        (pending / "environment.pkl").write_bytes(cloudpickle.dumps(model.get_env()))
        (pending / "rollout.pkl").write_bytes(cloudpickle.dumps(model.rollout_buffer))
        torch.save({"python": random.getstate(), "numpy": np.random.get_state(),
                    "torch": torch.get_rng_state(), "cuda": torch.cuda.get_rng_state_all()}, pending / "random.pt")
        atomic_json(pending / "state.json", {"schema_version": 1, "step": model.num_timesteps,
            "gymnasium_version": gymnasium.__version__, "sb3_version": stable_baselines3.__version__,
            "environment": self.value["parameters"]["environment"], "complete_rollout": True})
        atomic_json(pending / MARKER, {"context": context(self.value, FRAMEWORK),
            "step": model.num_timesteps, "mode": "full_state", "restores": RESTORES})
        pending.replace(target)
        write_catalog(self.value, {"schema_version": 2, "framework": FRAMEWORK,
            "format": FORMAT, "path": str(target), "step": model.num_timesteps})
        self.last_step = model.num_timesteps
        completed = sorted((path for path in root.glob("checkpoint-*")
            if path.name.removeprefix("checkpoint-").isdigit() and path.is_dir() and not path.is_symlink()
            and (path / MARKER).is_file()), key=lambda path: int(path.name.removeprefix("checkpoint-")))
        for previous in completed[:-2]:
            marker = json.loads((previous / MARKER).read_text())
            if marker.get("mode") == "full_state" and marker.get("context") == context(self.value, FRAMEWORK):
                shutil.rmtree(previous)

    def output(self):
        if not self.catalog.is_file(): return None
        saved = json.loads(self.catalog.read_text())
        return capture_checkpoint(self.value, saved["path"], FRAMEWORK, FORMAT, saved["step"], RESTORES)

    def load(self, algorithm):
        root = checked_checkpoint(self.value, FRAMEWORK, FORMAT)
        if root is None: return None
        import cloudpickle
        import gymnasium
        import numpy as np
        import stable_baselines3
        import torch
        state = json.loads((root / "state.json").read_text())
        if (state.get("schema_version") != 1 or state.get("complete_rollout") is not True or
            state.get("gymnasium_version") != gymnasium.__version__ or
            state.get("sb3_version") != stable_baselines3.__version__ or
            state.get("environment") != self.value["parameters"]["environment"]):
            raise ValueError("PPO recovery needs the original complete environment runtime")
        environment = cloudpickle.loads((root / "environment.pkl").read_bytes())
        if not supports_environment(environment):
            environment.close()
            raise ValueError("This environment cannot resume full training state. Start new optimization from the saved policy weights.")
        try:
            model = algorithm.load(root / "policy.zip", env=environment, device="cuda:0", force_reset=False)
            model.rollout_buffer = cloudpickle.loads((root / "rollout.pkl").read_bytes())
            if (model.num_timesteps != state["step"] or model.num_timesteps != self.value["inputs"]["checkpoint"]["step"] or
                model._last_obs is None or not model.rollout_buffer.full):
                raise ValueError("PPO native state differs from its saved rollout boundary")
            random_state = torch.load(root / "random.pt", map_location="cpu", weights_only=False)
            if len(random_state["cuda"]) != len(self.value["resources"]["gpu_ids"]):
                raise ValueError("PPO recovery needs the original CUDA device count")
            random.setstate(random_state["python"])
            np.random.set_state(random_state["numpy"])
            torch.set_rng_state(random_state["torch"])
            torch.cuda.set_rng_state_all(random_state["cuda"])
            self.last_step = model.num_timesteps
            local = Path(self.value["output_root"]) / ("checkpoint-" + str(model.num_timesteps))
            shutil.copytree(root, local)
            write_catalog(self.value, {"schema_version": 2, "framework": FRAMEWORK,
                "format": FORMAT, "path": str(local), "step": model.num_timesteps})
            return model
        except BaseException:
            environment.close()
            raise

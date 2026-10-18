"""Check environment state without policy inference or optimizer computation."""
import importlib.util
import unittest


@unittest.skipUnless(importlib.util.find_spec("stable_baselines3"), "PPO runtime is not installed")
class PPOCheckpointTests(unittest.TestCase):
    def test_local_environment_snapshot_keeps_steps_resets_and_random_state(self):
        import cloudpickle
        import gymnasium as gym
        import numpy as np
        from stable_baselines3.common.monitor import Monitor
        from stable_baselines3.common.vec_env import DummyVecEnv
        from ppo_checkpoint import supports_environment
        environment = DummyVecEnv([lambda: Monitor(gym.make("CartPole-v1"))])
        restored = None
        try:
            environment.seed(93)
            environment.reset()
            for action in [0, 1, 1]: environment.step(np.array([action]))
            self.assertTrue(supports_environment(environment))
            restored = cloudpickle.loads(cloudpickle.dumps(environment))
            for index in range(160):
                action = np.array([index % 2])
                actual, expected = restored.step(action), environment.step(action)
                for position in [0, 1, 2]: np.testing.assert_array_equal(actual[position], expected[position])
                self.assertEqual(actual[3][0].get("TimeLimit.truncated"), expected[3][0].get("TimeLimit.truncated"))
        finally:
            environment.close()
            if restored: restored.close()

    def test_other_environment_does_not_claim_complete_recovery(self):
        import gymnasium as gym
        from stable_baselines3.common.vec_env import DummyVecEnv
        from ppo_checkpoint import supports_environment
        environment = DummyVecEnv([lambda: gym.make("MountainCar-v0")])
        try: self.assertFalse(supports_environment(environment))
        finally: environment.close()


if __name__ == "__main__": unittest.main()

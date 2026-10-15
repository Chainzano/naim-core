"""Check operator stop/resume sequencing without network or model execution."""
import runpy
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

MixtureCycle = runpy.run_path(str(Path(__file__).with_name("run-speech-mixture.py")))["MixtureCycle"]


class ControlTests(unittest.TestCase):
    def test_two_attempts_resume_and_restart_is_idempotent(self):
        with tempfile.TemporaryDirectory() as temporary:
            class FakeCycle(MixtureCycle):
                def create(self, name, payload):
                    return "test"
                def request(self, path, body=None):
                    if path.endswith("/resume"):
                        self.resumes += 1
                        self.job["status"] = "running"
                    elif path.endswith("/stop"):
                        self.job["status"] = "stopped"
                        self.job["result"] = {"step": self.step, "world_size": 2,
                            "checkpoints": [{"resumable": True}], "elapsed_seconds": 10, "gpu_count": 2, "stop_reason": "operator_stop"}
                    return {"job": self.job}
                def metrics(self, _):
                    self.step += 3
                    return {"step": self.step}
                def wait(self, *args, **kwargs):
                    return self.job
            cycle = FakeCycle({}, {"token": "test-only"}, Path(temporary) / "state.json")
            cycle.job = {"status": "running"}; cycle.step = 0; cycle.resumes = 0
            with patch("time.sleep"):
                result = cycle.gate({})
                cycle.gate({})
            self.assertEqual(result["stop"]["step"], 3)
            self.assertEqual(result["resume"]["step"], 6)
            self.assertEqual(cycle.resumes, 1)

    def test_parent_stop_blocks_wait_until_explicit_resume(self):
        with tempfile.TemporaryDirectory() as temporary:
            class FakeCycle(MixtureCycle):
                def request(self, path, body=None, method=None):
                    self.calls.append(path)
                    if path == "runs/cycle":
                        self.controls += 1
                        return {"run": {"control": "stopped" if self.controls == 1 else "running"}}
                    return {"job": {"id": "reader", "status": "completed"}}
                def metrics(self, identifier):
                    return {}
            cycle = FakeCycle({}, {"token": "test-only"}, Path(temporary) / "state.json")
            cycle.run_id = "cycle"; cycle.calls = []; cycle.controls = 0
            with patch("time.sleep") as sleep:
                result = cycle.wait("reader", "reader", allow_stopped=True)
            self.assertEqual(result["status"], "completed")
            self.assertEqual(cycle.calls, ["runs/cycle", "runs/cycle", "jobs/reader", "runs/cycle"])
            sleep.assert_called_once_with(60)

    def test_run_plan_requires_a_recorded_cache_source(self):
        with tempfile.TemporaryDirectory() as temporary:
            config = {"run_prefix": "cycle", "sources": [{"name": "source", "dataset_job_id": "source-job",
                      "feature_cache_path": "/existing/features"}]}
            cycle = MixtureCycle(config, {"token": "test-only"}, Path(temporary) / "state.json")
            with self.assertRaisesRegex(ValueError, "NAIM job ID"):
                cycle.ensure_run()

    def test_auxiliary_metrics_do_not_erase_the_last_step(self):
        with tempfile.TemporaryDirectory() as temporary:
            class FakeCycle(MixtureCycle):
                def request(self, path, body=None):
                    if path.endswith("after=0"):
                        return {"events": [{"sequence": 1, "payload": {"step": 9}},
                                           {"sequence": 2, "payload": {"elapsed_seconds": 4}}]}
                    return {"events": []}
            cycle = FakeCycle({}, {"token": "test-only"}, Path(temporary) / "state.json")
            self.assertEqual(cycle.metrics("job")["step"], 9)
            self.assertEqual(cycle.metrics("job")["step"], 9)

    def test_time_limit_is_not_a_verified_operator_stop(self):
        with tempfile.TemporaryDirectory() as temporary:
            cycle = MixtureCycle({}, {"token": "test-only"}, Path(temporary) / "state.json")
            cycle.state["gate"] = {"stop": {"step": 1, "stop_reason": "time_limit"}}
            with patch.object(cycle, "create", return_value="job"):
                with self.assertRaisesRegex(RuntimeError, "operator stop"):
                    cycle.gate({})


if __name__ == "__main__":
    unittest.main()

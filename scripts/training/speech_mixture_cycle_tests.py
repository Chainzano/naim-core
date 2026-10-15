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
                            "checkpoints": [{"resumable": True}], "elapsed_seconds": 10, "gpu_count": 2}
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


if __name__ == "__main__":
    unittest.main()

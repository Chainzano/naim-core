import sys
import tempfile
import time
import unittest
from pathlib import Path

from lease_watchdog import deadline, request_stop, supervise


class LeaseWatchdogTests(unittest.TestCase):
    def test_expired_window_never_starts_work(self):
        with tempfile.TemporaryDirectory() as root:
            marker = Path(root) / "started"
            command = [sys.executable, "-c", f"open({str(marker)!r}, 'w').close()"]
            self.assertEqual(supervise(command, time.monotonic() - 1), 124)
            self.assertFalse(marker.exists())

    def test_kills_a_process_that_ignores_termination(self):
        started = time.monotonic()
        result = supervise([sys.executable, "-c", "import signal,time; signal.signal(signal.SIGTERM, signal.SIG_IGN); time.sleep(60)"],
                            started + 1, grace=0.2, margin=0.1)
        self.assertEqual(result, 124)
        self.assertLess(time.monotonic() - started, 3)

    def test_success_keeps_exit_code_and_removes_children(self):
        with tempfile.TemporaryDirectory() as root:
            marker = Path(root) / "orphan"
            script = ("import subprocess,sys; subprocess.Popen([sys.executable,'-c',"
                      f"\"import time; time.sleep(0.6); open({str(marker)!r},'w').close()\"], "
                      "stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)")
            self.assertEqual(supervise([sys.executable, "-c", script], time.monotonic() + 5, grace=0.2), 0)
            time.sleep(0.8)
            self.assertFalse(marker.exists(), "The launcher left an untracked child process.")

    def test_invalid_or_foreign_boot_is_rejected(self):
        for job in ({}, {"gpu_lease_deadline_monotonic_ms": True},
                    {"gpu_lease_deadline_monotonic_ms": 123, "gpu_lease_boot_id": "other"}):
            with self.assertRaises((ValueError, OSError)):
                deadline(job)

    def test_control_preserves_action_time_budget_and_operator_stop(self):
        import json
        from progress import Progress
        for configured, requested, expected in [
            ("time_limit", "gpu_lease_deadline", "time_limit"),
            ("gpu_budget", "gpu_lease_deadline", "gpu_budget"),
            ("time_limit", "operator_stop", "operator_stop"),
        ]:
            with self.subTest(configured=configured, requested=requested), tempfile.TemporaryDirectory() as root:
                job = {"job_id": "bounded", "assignment_id": 7, "output_root": root,
                       "training_config": {"workflow_limit_reason": configured}}
                request_stop(job, requested)
                self.assertEqual(json.loads((Path(root) / "control.json").read_text())["reason"], expected)
                progress = Progress(job)
                self.assertTrue(progress.should_stop())
                self.assertEqual(progress.stop_reason, expected)
                other = Progress({**job, "assignment_id": 8})
                self.assertFalse(other.should_stop())

    def test_cooperative_stop_can_save_before_the_original_deadline(self):
        with tempfile.TemporaryDirectory() as root:
            output = Path(root)
            script = (f"from pathlib import Path; import time; root=Path({root!r}); "
                      "exec(\"while not (root/'control.json').exists(): time.sleep(0.01)\"); "
                      "(root/'checkpoint').write_text('saved')")
            result = supervise([sys.executable, "-c", script], time.monotonic() + 1,
                grace=0.4, margin=0.1, on_stop=lambda reason: request_stop({"output_root":root, "assignment_id":7}, reason))
            self.assertEqual(result, 0)
            self.assertEqual((output / "checkpoint").read_text(), "saved")
            import json
            self.assertEqual(json.loads((output / "control.json").read_text())["reason"], "gpu_lease_deadline")


if __name__ == "__main__":
    unittest.main()

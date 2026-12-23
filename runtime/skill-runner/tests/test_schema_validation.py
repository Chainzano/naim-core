"""Tests for the lifetime of the JSON Schema validator."""

import subprocess
import tempfile
import time
import unittest
from pathlib import Path
from unittest.mock import patch

from naim_skill_runner import schema_validation


class SchemaValidationTests(unittest.TestCase):
    def test_expired_deadline_starts_no_process(self):
        with patch.object(subprocess, "run") as run:
            with self.assertRaises(TimeoutError):
                schema_validation.validate({}, {}, time.monotonic() - 1)
        run.assert_not_called()

    def test_slow_worker_stops_at_the_server_limit(self):
        with tempfile.TemporaryDirectory() as root:
            script = Path(root) / "slow_worker.py"
            script.write_text("import time; time.sleep(10)", encoding="utf-8")
            with patch.object(schema_validation, "__file__", str(script)),                     patch.object(schema_validation, "MAX_VALIDATION_SECONDS", 0.25):
                with self.assertRaises(TimeoutError) as caught:
                    schema_validation.validate({}, {}, time.monotonic() + 30)
            self.assertIsInstance(caught.exception.__cause__, subprocess.TimeoutExpired)
        self.assertEqual(schema_validation.validate({}, {}), "")

    def test_short_call_limits_the_worker(self):
        with patch.object(subprocess, "run",
                          side_effect=subprocess.TimeoutExpired("worker", 1)) as run:
            with self.assertRaises(TimeoutError):
                schema_validation.validate({}, {}, time.monotonic() + 1)
        self.assertGreater(run.call_args.kwargs["timeout"], 0)
        self.assertLessEqual(run.call_args.kwargs["timeout"], 1)

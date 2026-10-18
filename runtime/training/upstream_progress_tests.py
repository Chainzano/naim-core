"""Read the final scalar written immediately before a framework exits."""
import importlib.util
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

from executors.upstream import run


class UpstreamProgressTests(unittest.TestCase):
    @unittest.skipUnless(importlib.util.find_spec("tensorboard"), "requires the diffusion framework image")
    def test_fast_process_keeps_its_final_tensorboard_value(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            script = """import os, sys, time
from tensorboard.summary.writer.event_file_writer import EventFileWriter
from tensorboard.compat.proto.event_pb2 import Event
from tensorboard.compat.proto.summary_pb2 import Summary
writer = EventFileWriter(sys.argv[1])
writer.add_event(Event(wall_time=time.time(), step=3, summary=Summary(value=[Summary.Value(tag='train_loss', simple_value=.25), Summary.Value(tag='step', simple_value=999)])))
writer.flush()
writer.close()
os._exit(0)
"""
            value = {"output_root": str(root / "output"), "job_id": "scalar-check", "assignment_id": 1}
            environment = {"NAIM_EXECUTOR_OUTPUT": value["output_root"], "NAIM_TRAINING_JOB_ID": value["job_id"], "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            with patch.dict(os.environ, environment):
                run(value, [sys.executable, "-c", script, str(root / "logs")], root / "logs")
            metrics = [json.loads(line) for line in (root / "output/metrics.jsonl").read_text().splitlines()]
            self.assertTrue(any(row.get("step") == 3 and row.get("train_loss") == .25 for row in metrics))
            self.assertTrue(any(row.get("step") == 3 and row.get("framework_step") == 999 for row in metrics))


if __name__ == "__main__":
    unittest.main()

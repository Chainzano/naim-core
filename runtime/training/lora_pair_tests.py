"""CPU contract checks for the two-host LoRA loop."""
import socket
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

from lora_channel import Channel, HEADER, MAX_BYTES, read_exact
from synchronous_lora import Sampler, resolve_checkpoint, step_rate


class PairTests(unittest.TestCase):
    def test_schedule_at_resume(self):
        for schedule in ("linear", "constant", "cosine"):
            rates = [step_rate(schedule, 1, step, 10, 2) for step in range(10)]
            self.assertEqual(rates[:3], [0, 0.5, 1])
            self.assertEqual(step_rate(schedule, 1, 6, 10, 2), rates[6])
            self.assertAlmostEqual(rates[6], 1 if schedule == "constant" else 0.5)
        with self.assertRaises(ValueError):
            step_rate("unknown", 1, 0, 10, 0)

    def test_partition(self):
        for step in range(8):
            solo = Sampler(32, 45, 8, 1)
            pair = Sampler(32, 45, 4, 2)
            a, b = [pair.indices(step, i) for i in range(2)]
            self.assertTrue(set(a).isdisjoint(b))
            self.assertEqual(a + b, solo.indices(step, 0))

    def test_short_data(self):
        with self.assertRaises(ValueError):
            Sampler(7, 45, 4, 2)

    def test_checkpoint_selection(self):
        with tempfile.TemporaryDirectory() as name:
            root = Path(name)
            for step in (8, 10, 11):
                path = root / f"checkpoint-{step}"
                path.mkdir()
                if step != 11:
                    (path / "lora-state.json").touch()
            self.assertEqual(resolve_checkpoint(root / "new", {"resume_from_checkpoint": True,
                             "previous_output_root": name}), root / "checkpoint-10")

    def test_short_frame(self):
        with socket.socket() as unused:
            with self.assertRaises(ValueError):
                read_exact(unused, MAX_BYTES + 1)
        a, b = socket.socketpair()
        with a, b:
            b.sendall(b"123")
            b.shutdown(socket.SHUT_WR)
            with self.assertRaises(ConnectionResetError):
                read_exact(a, 4)

    def channel(self):
        value = Channel.__new__(Channel)
        value.digest = b"x" * 32
        value.retries = 0
        value.connection = None
        value.size = 4
        value.progress = SimpleNamespace(should_stop=lambda: False, emit=Mock())
        return value

    def test_replay_same_step_after_lost_reply(self):
        value = self.channel()
        left, right = socket.socketpair()
        failed, old = socket.socketpair()
        with left, right, failed, old, patch("lora_channel.time.sleep"):
            old.shutdown(socket.SHUT_WR)
            header = HEADER.pack(value.digest, 4)
            right.sendall(header + b"g" * 20)
            value.connect = Mock(side_effect=[failed, left])
            self.assertEqual(value.request(4, b"abcd"), b"g" * 20)
            self.assertEqual(value.retries, 1)
            for stream in (old, right):
                self.assertEqual(read_exact(stream, HEADER.size + 4), header + b"abcd")

    def test_wrong_identity(self):
        value = self.channel()
        a, b = socket.socketpair()
        with a, b:
            b.sendall(HEADER.pack(b"y" * 32, 0))
            value.connect = lambda: a
            with self.assertRaises(ValueError):
                value.serve(self.fail)

    def test_stop_during_retry(self):
        value = self.channel()
        value.progress.should_stop = lambda: True
        with self.assertRaises(InterruptedError):
            value.request(0, b"abcd")


if __name__ == "__main__":
    unittest.main()

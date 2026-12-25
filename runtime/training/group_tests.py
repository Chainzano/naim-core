"""Controller assignment, process isolation and ordered reduction contracts."""
from concurrent.futures import ThreadPoolExecutor
from importlib.util import find_spec
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock

from group_collective import Collective, Link
from group_launcher import describe, validate, workers_running


def assignment(root):
    workers = [{"node_name": "first", "gpu_ids": ["3", "5", "7"]},
               {"node_name": "second", "gpu_ids": ["0"]}]
    return {"node_name": "first", "training_config": {"gpu_ids": ["3", "5", "7"]},
            "training_group": {"id": "test:1", "mode": "independent", "workers": workers,
                               "world_size": 4, "node_index": 0, "rank_offset": 0},
            "output_root": str(root)}


class GroupTests(unittest.TestCase):
    def test_worker_failure_while_primary_waits(self):
        primary, peer = Mock(), Mock()
        primary.poll.return_value = None
        peer.poll.return_value = 1
        with self.assertRaisesRegex(RuntimeError, "worker 1 failed"):
            workers_running([primary, peer])
        peer.poll.return_value = 0
        self.assertTrue(workers_running([primary, peer]))
        primary.poll.return_value = 0
        self.assertFalse(workers_running([primary, peer]))

    @unittest.skipUnless(find_spec("jsonschema"), "requires manifest validation")
    def test_group_manifests(self):
        from executors import framework_manifests as manifests
        from executor_runtime import validate_manifest
        image = "example.invalid/naim/runtime@sha256:" + "a" * 64
        catalog = manifests.huggingface(image) + [
            build(image) for build in (manifests.tabular, manifests.reinforcement,
                                      manifests.forecasting, manifests.diffusion, manifests.video)]
        for manifest in catalog:
            validate_manifest(manifest)
            for op in manifest["operations"]:
                self.assertEqual(op["resources"].get("training_group", False),
                                 op["category"] == "train")

    def test_isolation(self):
        with tempfile.TemporaryDirectory() as root:
            job = assignment(root)
            validate(job)
            jobs = [describe(job, i) for i in range(3)]
            self.assertEqual(len({j["output_root"] for j in jobs}), 3)
            self.assertEqual([j["training_config"]["seed"] for j in jobs], [42, 43, 44])
            self.assertEqual([j["training_config"]["gpu_ids"] for j in jobs], [["3"], ["5"], ["7"]])
            self.assertNotIn("seed", job["training_config"])

    def test_canonical_gpu_ids(self):
        job = assignment(".")
        job.update(node_name="second")
        job["training_config"]["gpu_ids"] = ["/dev/dri/renderD128"]
        job["training_group"].update(rank_offset=3, node_index=1)
        validate(job)

    @unittest.skipUnless(find_spec("transformers"), "requires Trainer")
    def test_shared_checkpoint(self):
        with tempfile.TemporaryDirectory() as root:
            job = assignment(root)
            job["training_group"]["mode"] = "joint"
            job["training_config"].update(resume_from_checkpoint=True, training_resume_step=4)
            for step in (4, 8):
                path = Path(root) / "workers" / "1" / f"checkpoint-{step}"
                path.mkdir(parents=True)
                (path / "trainer_state.json").write_text(json.dumps({"global_step": step}))
            self.assertTrue(describe(job, 1)["training_config"]["resume_from_checkpoint"].endswith("checkpoint-4"))
            job["training_config"]["training_resume_step"] = 6
            with self.assertRaises(ValueError):
                describe(job, 1)

    def test_invalid_assignments(self):
        for key, value in [("world_size", 3), ("mode", "invalid"), ("rank_offset", 1), ("node_index", 1)]:
            job = assignment(".")
            job["training_group"][key] = value
            with self.assertRaises(ValueError):
                validate(job)
        job = assignment(".")
        job["training_group"]["workers"][1]["node_name"] = "first"
        with self.assertRaises(ValueError):
            validate(job)

    def test_final_header_has_no_second_write(self):
        link = Link(assignment(".")["training_group"], 1, None, False, Path("."), Path("."))
        connection = link.connection = Mock()
        connection.sendall.side_effect = [None, BrokenPipeError()]
        link.send(b"finish", b"", 0)
        connection.sendall.assert_called_once_with(b"finish")
        self.assertIs(link.connection, connection)

    def test_three_ranks_and_disconnect(self):
        with tempfile.TemporaryDirectory() as root, ThreadPoolExecutor(3) as pool:
            group = assignment(root)["training_group"]
            group["workers"].pop()
            group.update(mode="joint", world_size=3)
            links = [Collective(group, r, Path(root)) for r in range(3)]
            try:
                def run(i):
                    return links[i].reduce("test", bytes([i + 1]), lambda xs: bytes([sum(x[0] for x in xs)]))
                self.assertEqual(list(pool.map(run, range(3))), [bytes([6])] * 3)
                links[1].links[0].disconnect()
                self.assertEqual(list(pool.map(run, range(3))), [bytes([6])] * 3)
                sender = links[0].links[0]

                def lose_last_reply(header, payload, request_size):
                    sender.previous = (header, payload, request_size)
                    sender.disconnect()

                sender.send = lose_last_reply
                list(pool.map(lambda link: link.finish(2), links))
            finally:
                for link in links:
                    link.close()

    def test_tree_broadcast_and_replay(self):
        from group_optimizer import Updates

        class Model:
            def __init__(self, rank):
                self.rank = rank

            def save_raw(self, raw_format):
                return bytearray([self.rank] * 19)

        with tempfile.TemporaryDirectory() as root, ThreadPoolExecutor(3) as pool:
            group = assignment(root)["training_group"]
            group["workers"].pop()
            group.update(mode="joint", world_size=3)
            channels = [Collective(group, r, Path(root)) for r in range(3)]
            try:
                for channel in channels:
                    channel.chunk_bytes = 8
                updates = [Updates(channel) for channel in channels]
                receiver = channels[0].links[0]
                send = receiver.send
                requests = []

                def drop_first_tree_reply(header, payload, request_size):
                    requests.append(request_size)
                    if len(requests) == 2:
                        receiver.previous = (header, payload, request_size)
                        receiver.disconnect()
                    else:
                        send(header, payload, request_size)

                receiver.send = drop_first_tree_reply

                def tree(losses):
                    return list(pool.map(lambda r: updates[r].tree(Model(r), losses[r]), range(3)))

                self.assertEqual(tree([2.0, 2.0, 1.0]), [bytes([2] * 19)] * 3)
                self.assertEqual(requests, [24, 0, 0, 0])
                self.assertEqual(tree([1.0, 1.0, 2.0]), [bytes(19)] * 3)
                self.assertEqual([update.rounds for update in updates], [2] * 3)
            finally:
                for channel in channels:
                    channel.close()

    @unittest.skipUnless(find_spec("torch") and find_spec("numpy"), "requires torch and numpy")
    def test_optimizer(self):
        code = """
import os, torch
from group_optimizer import current, synchronize
weight = torch.nn.Parameter(torch.ones(4, dtype=torch.float16))
matrix = torch.nn.Parameter(torch.ones((3, 5)).transpose(0, 1))
empty = torch.nn.Parameter(torch.empty(0))
opt = torch.optim.SGD([weight, matrix, empty], lr=.125)
with synchronize():
    current().channel.chunk_bytes = 12
    for step in (1, 2):
        rank_value = float(int(os.environ["NAIM_GROUP_RANK"]) + 1)
        weight.grad = torch.full_like(weight, rank_value)
        matrix.grad = torch.full_like(matrix, rank_value)
        opt.step()
        for parameter in (weight, matrix):
            expected = torch.full_like(parameter, 1 - step * .25)
            torch.testing.assert_close(parameter.detach(), expected, rtol=0, atol=0)
        assert not matrix.is_contiguous()
"""
        self.processes(code)

    @unittest.skipUnless(find_spec("torch") and find_spec("xgboost"), "requires XGBoost")
    def test_boosted_tree_rounds(self):
        self.processes("""
import numpy as np
import xgboost as xgb
from types import SimpleNamespace
from executors.tabular import fit
from group_optimizer import synchronize, current
rows = np.arange(60).reshape(-1, 2)
train = xgb.DMatrix(rows, label=rows[:,0] ** 2)
options = dict(device="cpu", tree_method="hist", objective="reg:squarederror", eval_metric="rmse")
with synchronize():
    model = fit(xgb, options, train, train, None, 2, SimpleNamespace(after_iteration=lambda *args: False))
    assert model.num_boosted_rounds() == 2
    result = model.predict(train).tobytes()
    assert current().channel.reduce("predictions", result, lambda items: items[0]) == result
""")

    def processes(self, code):
        with tempfile.TemporaryDirectory() as root:
            job = assignment(root)
            group = job["training_group"]
            group["workers"].pop()
            group.update(mode="joint", world_size=3)
            spec = Path(root) / "job.json"
            spec.write_text(json.dumps(job))
            processes = [subprocess.Popen([sys.executable, "-B", "-c", code], cwd=Path(__file__).parent,
                         env=dict(os.environ, OMP_NUM_THREADS="1", NAIM_GROUP_RANK=str(i), NAIM_GROUP_SPEC=str(spec),
                                  NAIM_GROUP_WORK=root, NAIM_GROUP_DIGEST="test")) for i in range(3)]
            try:
                for process in processes:
                    self.assertEqual(process.wait(60), 0)
                self.assertEqual(len(list(Path(root).glob("*.finished"))), 3)
            finally:
                for process in processes:
                    if process.poll() is None:
                        process.kill()
                    process.wait()


if __name__ == "__main__":
    unittest.main()

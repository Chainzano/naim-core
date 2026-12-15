"""Tests of the call cgroups.

`FakeRootTests` use a plain folder in place of the cgroup2 root. Set
NAIM_SKILL_RUNNER_CGROUP_TEST=1 to run `DelegatedRootTests` on a real
delegated cgroup2 root (the service container after hostd ran the cgroup
helper); they wait up to two minutes for the delegation.
"""

from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

from naim_skill_runner.cgroups import (CALL_CPU, CALL_PIDS, DEFAULT_ROOT,
                                       INTERPRETER_MEMORY_MB, CgroupManager,
                                       mount_cgroup2)
from naim_skill_runner.sandbox import (START_BARRIER, WARM_MEMORY_MB,
                                       BubblewrapLauncher, kill_process_group)


class FakeRootTests(unittest.TestCase):
    def setUp(self) -> None:
        folder = tempfile.TemporaryDirectory(prefix="naim-cgroup-test-")
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        (self.root / "cgroup.controllers").write_text("cpuset cpu io memory pids\n")
        (self.root / "cgroup.procs").write_text("")
        (self.root / "cgroup.subtree_control").write_text("")

    def test_layout_and_controllers(self):
        manager = CgroupManager(self.root)
        self.assertTrue(manager.ensure())
        self.assertTrue((self.root / "supervisor").is_dir())
        self.assertEqual((self.root / "cgroup.subtree_control").read_text(),
                         "+memory +pids +cpu")
        self.assertEqual(
            (self.root / "calls" / "cgroup.subtree_control").read_text(),
            "+memory +pids +cpu")

    def test_root_processes_move_to_the_supervisor(self):
        (self.root / "cgroup.procs").write_text("41\n42\n")
        self.assertTrue(CgroupManager(self.root).ensure())
        # A plain file keeps only the last written process ID.
        self.assertEqual((self.root / "supervisor" / "cgroup.procs").read_text(),
                         "42")

    def test_call_limits(self):
        manager = CgroupManager(self.root)
        manager.ensure()
        call = manager.create_call(256)
        self.assertEqual(call.path.parent, self.root / "calls")
        self.assertEqual((call.path / "memory.max").read_text(),
                         str((256 + INTERPRETER_MEMORY_MB) * 1024 * 1024))
        self.assertEqual((call.path / "pids.max").read_text(), str(CALL_PIDS))
        self.assertEqual((call.path / "cpu.max").read_text(), CALL_CPU)
        self.assertEqual((call.path / "memory.oom.group").read_text(), "1")
        self.assertFalse((call.path / "memory.swap.max").exists())
        self.assertFalse(call.memory_limit_hit())
        (call.path / "memory.events").write_text("oom 1\noom_kill 1\n")
        self.assertTrue(call.memory_limit_hit())
        call.attach(1234)
        self.assertEqual((call.path / "cgroup.procs").read_text(), "1234")
        call.limit_memory(128)
        self.assertEqual((call.path / "memory.max").read_text(),
                         str((128 + INTERPRETER_MEMORY_MB) * 1024 * 1024))
        call.remove()
        self.assertEqual((call.path / "cgroup.kill").read_text(), "1")

    def test_missing_controllers_and_missing_root(self):
        (self.root / "cgroup.controllers").write_text("cpu io\n")
        self.assertFalse(CgroupManager(self.root).ensure())
        self.assertFalse(CgroupManager(self.root / "missing").ensure())

    def test_not_delegated_root_is_tried_again(self):
        manager = CgroupManager(self.root / "later")
        self.assertFalse(manager.ensure())
        (self.root / "later").mkdir()
        for name, text in (("cgroup.controllers", "memory pids cpu"),
                           ("cgroup.procs", ""),
                           ("cgroup.subtree_control", "")):
            (self.root / "later" / name).write_text(text)
        self.assertTrue(manager.ensure())


@unittest.skipUnless(os.environ.get("NAIM_SKILL_RUNNER_CGROUP_TEST") == "1",
                     "needs a delegated cgroup2 root")
class DelegatedRootTests(unittest.TestCase):
    """The kernel applies the call limits (run in the service container)."""

    @classmethod
    def setUpClass(cls) -> None:
        mount_cgroup2(DEFAULT_ROOT)
        cls.manager = CgroupManager(DEFAULT_ROOT)
        deadline = time.monotonic() + 120
        while not cls.manager.ensure():
            if time.monotonic() > deadline:
                raise AssertionError("the cgroup was not delegated")
            time.sleep(1)

    def start(self, memory_mb: int, *command: str):
        call = self.manager.create_call(memory_mb)
        self.addCleanup(call.remove)
        process = subprocess.Popen([*START_BARRIER, *command],
                                   stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE,
                                   stderr=subprocess.PIPE)
        call.attach(process.pid)
        process.stdin.write(b"\n")
        process.stdin.flush()
        return call, process

    def test_memory_max_stops_the_call(self):
        call, process = self.start(
            64, sys.executable, "-c",
            "data = bytearray(512 * 1024 * 1024)\nprint('allocated')")
        stdout, _ = process.communicate(timeout=60)
        events = (call.path / "memory.events").read_text()
        print(f"\nmemory.max={(call.path / 'memory.max').read_text().strip()} "
              f"exit={process.returncode} {events.split()}")
        self.assertNotIn(b"allocated", stdout)
        self.assertEqual(process.returncode, -9)
        self.assertTrue(call.memory_limit_hit())

    def test_warm_sandbox_waits_in_its_call_cgroup(self):
        launcher = BubblewrapLauncher(cgroups=self.manager, warm=1)
        self.addCleanup(launcher.close)
        launcher.prestart()
        sandbox = launcher._idle[0]
        memory = sandbox.call.path / "memory.max"
        self.assertIn(str(sandbox.process.pid),
                      (sandbox.call.path / "cgroup.procs").read_text().split())
        self.assertEqual(int(memory.read_text()),
                         (WARM_MEMORY_MB + INTERPRETER_MEMORY_MB) * 1024 * 1024)
        launched = launcher.start([], 128, 1000)
        self.addCleanup(launched.cleanup)
        self.assertIs(launched.process, sandbox.process)
        self.assertEqual(int(memory.read_text()),
                         (128 + INTERPRETER_MEMORY_MB) * 1024 * 1024)
        self.assertEqual(launched.start_limits,
                         [("RLIMIT_AS", 128 * 1024 * 1024)])
        kill_process_group(launched.process)
        launched.process.communicate()

    def test_pids_max_stops_new_processes(self):
        call, process = self.start(
            64, "/bin/sh", "-c",
            "started=0; i=0; while [ $i -lt 20 ]; do "
            "if sleep 3 & then started=$((started+1)); fi; i=$((i+1)); done; "
            "echo started=$started; wait")
        stdout, stderr = process.communicate(timeout=60)
        events = (call.path / "pids.events").read_text()
        peak = (call.path / "pids.peak").read_text().strip()
        print(f"\npids.max={(call.path / 'pids.max').read_text().strip()} "
              f"peak={peak} {events.split()} {stdout.decode().strip()} "
              f"{stderr.decode().strip()[:200]}")
        self.assertLessEqual(int(peak), CALL_PIDS)
        self.assertIn("max", events)
        self.assertNotEqual(events.split()[1], "0")


if __name__ == "__main__":
    unittest.main()

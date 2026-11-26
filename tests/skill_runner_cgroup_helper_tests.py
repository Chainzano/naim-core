#!/usr/bin/env python3
"""Check the policy and path rules of the skill-runner cgroup helper."""
import importlib.util
import os
from pathlib import Path
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location(
    "skill_runner_cgroup",
    Path(__file__).resolve().parents[1] / "scripts/naim-skill-runner-cgroup.py")
HELPER = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(HELPER)

CONTAINER_ID = "a" * 64


def runner_info(**changes):
    info = {
        "Id": CONTAINER_ID,
        "Config": {"User": "18170:18170", "Labels": {"naim.role": "skill-runner"}},
        "HostConfig": {"Privileged": False, "ReadonlyRootfs": True, "CapDrop": ["ALL"],
                       "CgroupnsMode": "private", "CgroupParent": ""},
        "State": {"Running": True, "Pid": 4242},
    }
    for path, value in changes.items():
        section, key = path.split(".")
        info[section][key] = value
    return info


class HelperTests(unittest.TestCase):
    def test_only_a_confined_runner_is_delegated(self):
        self.assertEqual(HELPER.check_container(runner_info()), CONTAINER_ID)
        for change in ({"Config.Labels": {"naim.role": "skills"}},
                       {"Config.User": "0:0"},
                       {"HostConfig.Privileged": True},
                       {"HostConfig.ReadonlyRootfs": False},
                       {"HostConfig.CapDrop": []},
                       {"HostConfig.CgroupnsMode": "host"},
                       {"State.Running": False},
                       {"Config.Labels": None}):
            with self.subTest(change=change):
                with self.assertRaises(ValueError):
                    HELPER.check_container(runner_info(**change))
        with self.assertRaises(ValueError):
            HELPER.check_container({**runner_info(), "Id": "../" + CONTAINER_ID[3:]})

    def test_container_cgroup_path(self):
        self.assertEqual(HELPER.container_scope("systemd", "", CONTAINER_ID),
                         f"system.slice/docker-{CONTAINER_ID}.scope")
        self.assertEqual(HELPER.container_scope("systemd", "naim-plane.slice", CONTAINER_ID),
                         f"naim.slice/naim-plane.slice/docker-{CONTAINER_ID}.scope")
        self.assertEqual(HELPER.container_scope("cgroupfs", "", CONTAINER_ID),
                         f"docker/{CONTAINER_ID}")
        self.assertEqual(HELPER.container_scope("cgroupfs", "/naim/runners", CONTAINER_ID),
                         f"naim/runners/{CONTAINER_ID}")
        for driver, parent in (("systemd", "../x.slice"), ("systemd", "system"),
                               ("cgroupfs", "/a/../b"), ("cgroupfs", "/"), ("none", "")):
            with self.subTest(driver=driver, parent=parent):
                with self.assertRaises(ValueError):
                    HELPER.container_scope(driver, parent, CONTAINER_ID)

    @unittest.skipUnless(Path("/proc/self/fd").is_dir(), "needs Linux /proc")
    def test_delegation_changes_only_the_delegated_files(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            for name in ("cgroup.controllers", "cgroup.procs", "cgroup.threads",
                         "cgroup.subtree_control", "memory.max"):
                (root / name).write_text("")
            changed = []
            original = os.chown
            uid = os.getuid()
            try:
                os.chown = lambda name, *args, **kwargs: changed.append(name)
                HELPER.delegate(root, uid=uid)
            finally:
                os.chown = original
            self.assertEqual(changed, ["cgroup.procs", "cgroup.threads",
                                       "cgroup.subtree_control"])
            (root / "cgroup.controllers").unlink()
            with self.assertRaises(ValueError):
                HELPER.delegate(root, uid=uid)


if __name__ == "__main__":
    unittest.main()

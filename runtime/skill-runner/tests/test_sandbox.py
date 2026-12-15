"""Tests of the bubblewrap barrier.

These packages break the static rules on purpose. The sandbox must stop them
even when the first barrier misses them. Set NAIM_SKILL_LAUNCHER=bubblewrap
to make these tests fail, not skip, on a machine without bubblewrap.
"""

from __future__ import annotations

import base64
import os
import platform
import shutil
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from naim_skill_runner import (BackendReply, BubblewrapLauncher, Limits,
                               SkillPackage, SkillRunner)
from naim_skill_runner import sandbox as sandbox_module
from naim_skill_runner.__main__ import main
from naim_skill_runner.launchers import make_launcher

from .fixtures import (ANY_INPUT, ANY_OUTPUT, PDF_INPUT, PDF_OUTPUT,
                       PackageTestCase, launcher_name, minimal_pdf,
                       seccomp_filter, single_skill)

REQUIRED = launcher_name() == "bubblewrap"
AVAILABLE = shutil.which("bwrap") is not None


FILTER = seccomp_filter()


@unittest.skipUnless(REQUIRED or AVAILABLE, "bubblewrap is not available")
class SandboxTests(PackageTestCase):
    def launcher(self) -> BubblewrapLauncher:
        return BubblewrapLauncher()

    def probe(self, body: str, imports: str = "", *,
              launcher: BubblewrapLauncher | None = None,
              package: SkillPackage | None = None, **options) -> dict:
        if package is None:
            source = imports + "\n" + single_skill("probe", body)
            package = self.package("probe", {"skill.py": source})
        outcome = SkillRunner(launcher or self.launcher()).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT,
            **options)
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        return outcome.result

    def test_no_network(self):
        result = self.probe("""
            connection = socket.create_connection(("1.1.1.1", 53), timeout=2)
            return {"connected": True}
        """, "import socket")
        self.assertEqual(result["status"], "error")
        self.assertIn("OSError", result["message"])

    def test_no_host_files(self):
        home = os.path.expanduser("~")
        result = self.probe(f"""
            found = []
            for path in ("/etc/passwd", "/etc/hostname", {home!r}, "/root",
                         "/var/run/docker.sock"):
                try:
                    with open(path, "rb") as stream:
                        stream.read(1)
                    found.append(path)
                except OSError:
                    pass
            return {{"found": found}}
        """)
        self.assertEqual(result["data"], {"found": []}, result)

    def test_system_is_read_only_and_tmp_is_private(self):
        result = self.probe("""
            with open("/tmp/note.txt", "w") as stream:
                stream.write("ok")
            try:
                open("/usr/naim-skill-probe", "w")
                system = "writable"
            except OSError:
                system = "read-only"
            return {"system": system, "tmp": os.listdir("/tmp")}
        """, "import os")
        self.assertEqual(result["data"], {"system": "read-only",
                                          "tmp": ["note.txt"]})

    def test_clean_environment(self):
        os.environ["NAIM_SKILL_RUNNER_CANARY"] = "host-secret"
        self.addCleanup(os.environ.pop, "NAIM_SKILL_RUNNER_CANARY")
        result = self.probe('return {"names": sorted(os.environ)}',
                            "import os")
        self.assertNotIn("NAIM_SKILL_RUNNER_CANARY", result["data"]["names"])
        self.assertIn("HOME", result["data"]["names"])

    def test_private_process_space(self):
        result = self.probe('return {"pids": [p for p in os.listdir("/proc") '
                            'if p.isdigit()]}', "import os")
        self.assertLessEqual(len(result["data"]["pids"]), 3)

    def test_sandbox_stays_in_the_launcher_process_group(self):
        # The group and session leaders are outside the sandbox PID
        # namespace (the launcher), so both IDs are 0 in the sandbox.
        # With --new-session the sandbox PID 1 led both (1 and 1), and a
        # group kill of the launcher could miss the sandbox.
        result = self.probe('return {"group": os.getpgrp(), '
                            '"session": os.getsid(0)}', "import os")
        self.assertEqual(result["data"], {"group": 0, "session": 0},
                         result)

    def test_no_nested_user_namespace(self):
        result = self.probe("""
            os.unshare(os.CLONE_NEWUSER)
            return {"unshared": True}
        """, "import os")
        self.assertEqual(result["status"], "error")

    def test_no_new_processes(self):
        result = self.probe("""
            pid = os.fork()
            if pid == 0:
                os._exit(0)
            return {"forked": True}
        """, "import os")
        self.assertEqual(result["status"], "error")
        self.assertIn("BlockingIOError", result["message"])

    def test_memory_limit(self):
        result = self.probe('data = bytearray(1024 * 1024 * 1024)\n'
                            'return {"size": len(data)}',
                            limits=Limits(memory_mb=256))
        self.assertEqual(result["status"], "error")
        self.assertIn("MemoryError", result["message"])

    def test_pinned_libraries_load_in_the_limits(self):
        result = self.probe("""
            frame = pd.DataFrame({"amount": [2.5, 4.0, 10.0]})
            return {"total": float(frame["amount"].sum()),
                    "numpy": np.__version__}
        """, "import numpy as np\nimport pandas as pd")
        self.assertEqual(result["data"]["total"], 16.5)

    def test_address_space_limit_is_the_call_limit(self):
        result = self.probe(
            'return {"limit": list(resource.getrlimit(resource.RLIMIT_AS))}',
            "import resource", limits=Limits(memory_mb=256))
        self.assertEqual(result["data"]["limit"], [256 * 1024 * 1024] * 2)

    def test_run_loads_no_test_modules(self):
        # The program loads `unittest`, `naim_skill.testing` and numpy only
        # when a skill needs them.
        result = self.probe("""
            return {"loaded": sorted(set(sys.modules) & {
                "numpy", "unittest", "naim_skill.testing"})}
        """, "import sys")
        self.assertEqual(result["data"], {"loaded": []})

    def test_numpy_is_seeded_when_a_skill_imports_it(self):
        result = self.probe("""
            import numpy
            return {"value": float(numpy.random.random())}
        """)
        self.assertEqual(result["data"], {"value": 0.5488135039273248})

    def test_pdf_word_count_on_the_device(self):
        pdf = minimal_pdf(["NAIM runs skills", "naim and NAIM"])

        def files(op, args, timeout):
            return BackendReply(base64.b64encode(pdf).decode(),
                                receipt={"op": op, "path": args["path"]})

        outcome = SkillRunner(BubblewrapLauncher(), {"files": files}).run(
            self.pdf_chain(), {"grantId": "g", "path": "doc.pdf",
                               "word": "naim"},
            input_schema=PDF_INPUT, output_schema=PDF_OUTPUT)
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        self.assertEqual(outcome.result["data"]["count"], 3)


class WarmSandboxTests(SandboxTests):
    """The sandbox tests again, each run in a warm sandbox."""

    def launcher(self) -> BubblewrapLauncher:
        launcher = BubblewrapLauncher(warm=1)
        self.addCleanup(launcher.close)
        launcher.prestart()
        self.assertEqual(launcher.idle(), 1)
        return launcher

    def test_sandbox_sees_only_the_packages_of_its_call(self):
        launcher = self.launcher()
        result = self.probe("""
            return {"skills": os.listdir("/opt/naim-skill-packages/skills")}
        """, "import os", launcher=launcher)
        self.assertEqual(result["data"], {"skills": ["probe"]})
        source = "import os\n" + single_skill("other", """
            return {"skills": os.listdir("/opt/naim-skill-packages/skills")}
        """)
        other = self.package("other", {"skill.py": source})
        launcher.prestart()
        self.assertEqual(launcher.idle(), 1)
        result = self.probe("", launcher=launcher, package=other)
        self.assertEqual(result["data"], {"skills": ["other"]})

    def test_package_folder_is_read_only(self):
        result = self.probe("""
            found = {}
            folder = os.path.dirname(__file__)
            for path in (os.path.join(folder, "note.txt"),
                         os.path.join(os.path.dirname(folder), "note.txt")):
                try:
                    open(path, "w")
                    found[path] = "writable"
                except OSError:
                    found[path] = "read-only"
            return found
        """, "import os")
        self.assertEqual(set(result["data"].values()), {"read-only"},
                         result)

    def test_link_in_a_package_does_not_reach_host_files(self):
        secret = self.root / "secret.txt"
        secret.write_text("host-secret", encoding="utf-8")
        source = "import os\n" + single_skill("probe", """
            path = os.path.join(os.path.dirname(__file__), "secret")
            try:
                with open(path, encoding="utf-8") as stream:
                    return {"text": stream.read()}
            except OSError as error:
                return {"error": type(error).__name__}
        """)
        package = self.package("probe", {"skill.py": source})
        os.symlink(secret, package.directory / "secret")
        result = self.probe("", package=package)
        self.assertEqual(result["data"], {"error": "FileNotFoundError"})

    def test_each_warm_sandbox_serves_one_run(self):
        launcher = self.launcher()
        body = """
            found = sorted(os.listdir("/tmp"))
            with open("/tmp/mark.txt", "w") as stream:
                stream.write("run")
            return {"tmp": found}
        """
        first = self.probe(body, "import os", launcher=launcher)
        launcher.prestart()
        second = self.probe(body, "import os", launcher=launcher)
        self.assertEqual(first["data"], {"tmp": []})
        self.assertEqual(second["data"], {"tmp": []})

    def test_failed_package_copy_starts_the_run_cold(self):
        launcher = self.launcher()
        [sandbox] = launcher._idle

        def fail(*_args, **_kwargs):
            raise OSError("no space left on device")

        with mock.patch.object(sandbox_module.shutil, "copytree", fail):
            result = self.probe("""
                return {"skills": os.listdir("/opt/naim-skill-packages/skills")}
            """, "import os", launcher=launcher)
        self.assertEqual(result["data"], {"skills": ["probe"]})
        self.assertIsNotNone(sandbox.process.poll())
        self.assertFalse(sandbox.folder.exists())

    def test_stale_warm_folders_are_removed(self):
        stale = Path(tempfile.mkdtemp(prefix=sandbox_module.WARM_PREFIX))
        (stale / "probe").mkdir()
        self.addCleanup(shutil.rmtree, stale, True)
        BubblewrapLauncher.remove_stale_folders()
        self.assertFalse(stale.exists())

    def test_closed_launcher_starts_no_warm_sandbox(self):
        launcher = BubblewrapLauncher(warm=2)
        launcher.close()
        launcher.prestart()
        self.assertEqual(launcher.idle(), 0)
        result = self.probe('return {"ok": True}', launcher=launcher)
        self.assertEqual(result["data"], {"ok": True})
        self.assertEqual(launcher.idle(), 0)


@unittest.skipUnless(FILTER is not None, "libseccomp bindings are not available")
class SeccompFilterTests(PackageTestCase):
    def test_filter_is_a_bpf_program(self):
        # A classic BPF instruction has 8 bytes.
        self.assertEqual(len(FILTER) % 8, 0)
        self.assertGreater(len(FILTER), 8 * 40)

    def test_export_per_architecture(self):
        filters = {}
        for arch in ("x86_64", "aarch64"):
            out = self.root / f"naim-skill-seccomp-{arch}.bpf"
            self.assertEqual(main(["seccomp", "--arch", arch, "--out",
                                   str(out)]), 0)
            filters[arch] = out.read_bytes()
            self.assertEqual(len(filters[arch]) % 8, 0)
        self.assertNotEqual(filters["x86_64"], filters["aarch64"])
        native = {"x86_64": "x86_64", "aarch64": "aarch64"}.get(
            platform.machine())
        if native:
            self.assertEqual(filters[native], FILTER)

    @unittest.skipUnless(REQUIRED or AVAILABLE, "bubblewrap is not available")
    def test_exported_filter_in_the_client_launcher(self):
        out = self.root / "filter.bpf"
        out.write_bytes(FILTER)
        source = "import ctypes\nimport errno\n" + single_skill("probe", """
            libc = ctypes.CDLL(None, use_errno=True)
            ctypes.set_errno(0)
            libc.unshare(0x10000000)
            return {"errno": errno.errorcode.get(ctypes.get_errno(), "")}
        """)
        package = self.package("probe", {"skill.py": source})
        outcome = SkillRunner(make_launcher("bubblewrap", seccomp=out)).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT)
        self.assertEqual(outcome.result["data"], {"errno": "EPERM"},
                         outcome.to_json())

    @unittest.skipUnless(REQUIRED or AVAILABLE, "bubblewrap is not available")
    @unittest.skipUnless(platform.machine() == "x86_64",
                         "the test uses x86_64 system call numbers")
    def test_program_calls_are_denied(self):
        source = "import ctypes\nimport errno\n" + single_skill("probe", """
            libc = ctypes.CDLL(None, use_errno=True)
            libc.syscall.restype = ctypes.c_long
            found = {}
            for name, number in (("mount", 165), ("unshare", 272),
                                 ("ptrace", 101), ("io_uring_setup", 425),
                                 ("keyctl", 250), ("clone3", 435),
                                 ("open_tree", 428), ("fsopen", 430),
                                 ("pidfd_getfd", 438), ("mount_setattr", 442)):
                ctypes.set_errno(0)
                result = libc.syscall(number, 0, 0, 0, 0, 0)
                found[name] = errno.errorcode.get(ctypes.get_errno(), "")
                if result >= 0:
                    found[name] = "allowed"
            return found
        """)
        package = self.package("probe", {"skill.py": source})
        outcome = SkillRunner(BubblewrapLauncher(seccomp_filter=FILTER)).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT)
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        self.assertEqual(outcome.result["data"], {
            "mount": "EPERM", "unshare": "EPERM", "ptrace": "EPERM",
            "io_uring_setup": "EPERM", "keyctl": "EPERM", "clone3": "ENOSYS",
            "open_tree": "EPERM", "fsopen": "EPERM", "pidfd_getfd": "EPERM",
            "mount_setattr": "EPERM"})



def apparmor_profile() -> str:
    try:
        with open("/proc/self/attr/current", encoding="utf-8") as stream:
            return stream.read().split(" ")[0].strip()
    except OSError:
        return ""


@unittest.skipUnless(apparmor_profile() == "naim-skill-runner",
                     "runs only under the naim-skill-runner AppArmor profile")
class AppArmorProfileTests(PackageTestCase):
    def test_unmasked_kernel_files_are_denied(self):
        source = single_skill("probe", """
            found = {}
            for path in ("/proc/keys", "/proc/timer_list", "/proc/interrupts",
                         "/proc/sched_debug", "/proc/acpi", "/proc/cpuinfo"):
                try:
                    if path == "/proc/acpi":
                        found[path] = len(os.listdir(path)) >= 0
                    else:
                        with builtins.open(path, "rb") as stream:
                            stream.read(1)
                        found[path] = True
                except FileNotFoundError:
                    found[path] = None
                except OSError:
                    found[path] = False
            return found
        """)
        package = self.package("probe", {
            "skill.py": "import builtins\nimport os\n" + source})
        outcome = SkillRunner(BubblewrapLauncher()).run(
            [package], {}, input_schema=ANY_INPUT, output_schema=ANY_OUTPUT)
        self.assertEqual(outcome.status, "completed", outcome.to_json())
        found = outcome.result["data"]
        self.assertTrue(found.pop("/proc/cpuinfo"))
        # A file that the kernel does not have is also not readable.
        self.assertTrue(all(value in (False, None) for value in found.values()),
                        found)


if __name__ == "__main__":
    unittest.main()

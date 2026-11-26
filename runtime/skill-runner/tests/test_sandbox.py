"""Tests of the bubblewrap barrier.

These packages break the static rules on purpose. The sandbox must stop them
even when the first barrier misses them. Set NAIM_SKILL_RUNNER_SANDBOX=bwrap
to make these tests fail, not skip, on a machine without bubblewrap.
"""

from __future__ import annotations

import base64
import os
import shutil
import unittest

from naim_skill_runner import (BackendReply, BubblewrapLauncher, Limits,
                               SkillRunner)

from .fixtures import (ANY_INPUT, ANY_OUTPUT, PDF_INPUT, PDF_OUTPUT,
                       PackageTestCase, minimal_pdf, sandbox_mode,
                       single_skill)

REQUIRED = sandbox_mode() == "bwrap"
AVAILABLE = shutil.which("bwrap") is not None


@unittest.skipUnless(REQUIRED or AVAILABLE, "bubblewrap is not available")
class SandboxTests(PackageTestCase):
    def probe(self, body: str, imports: str = "", **options) -> dict:
        source = imports + "\n" + single_skill("probe", body)
        package = self.package("probe", {"skill.py": source})
        outcome = SkillRunner(BubblewrapLauncher()).run(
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


if __name__ == "__main__":
    unittest.main()

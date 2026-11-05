"""Check the real role-verifier launch boundary without Docker or model code."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]
SCRIPT = REPO / "scripts/verify-inference-role.sh"


class InferenceRoleVerifierTests(unittest.TestCase):
    def run_verifier(self, kind="vllm", fail=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            record = root / "call.json"
            docker = root / "docker"
            docker.write_text(
                "#!" + sys.executable + "\n"
                "import json,os,pathlib,sys\n"
                "body=sys.stdin.read()\n"
                "compile(body,'role-probe','exec')\n"
                "pathlib.Path(os.environ['ROLE_CALL']).write_text(json.dumps(sys.argv[1:]))\n"
                "raise SystemExit(23 if os.environ['ROLE_FAIL']=='1' else 0)\n")
            docker.chmod(0o755)
            result = subprocess.run(["bash", str(SCRIPT), "fixture-image", kind, str(docker)],
                                    env={**os.environ, "ROLE_CALL": str(record),
                                         "ROLE_FAIL": "1" if fail else "0"},
                                    capture_output=True, text=True, timeout=10)
            return result, json.loads(record.read_text()) if record.exists() else None

    def test_both_images_are_checked_under_protected_runtime_context(self):
        for kind in ("infer", "vllm"):
            with self.subTest(kind=kind):
                result, args = self.run_verifier(kind)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(args[0], "run")
                for option, value in (("--user", "10004:10004"), ("--runtime", "runc"),
                                      ("--network", "none"), ("--cap-drop", "ALL"),
                                      ("--security-opt", "no-new-privileges:true")):
                    self.assertEqual(args[args.index(option) + 1], value)
                self.assertIn("--read-only", args)
                self.assertIn("/tmp:rw,nosuid,nodev,mode=1777", args)
                self.assertIn("/naim/private:rw,nosuid,nodev,uid=10004,gid=10004,mode=0700", args)
                self.assertEqual(args[-3:], ["fixture-image", "-", kind])
                self.assertNotIn("--privileged", args)
                self.assertFalse(any(value.startswith(("USER=", "LOGNAME=")) for value in args))

    def test_role_import_or_help_failure_stops_the_verifier(self):
        result, args = self.run_verifier(fail=True)
        self.assertEqual(result.returncode, 23)
        self.assertIsNotNone(args)

    def test_unknown_image_kind_does_not_start_a_container(self):
        result, args = self.run_verifier("foreign")
        self.assertEqual(result.returncode, 2)
        self.assertIsNone(args)


if __name__ == "__main__":
    unittest.main()

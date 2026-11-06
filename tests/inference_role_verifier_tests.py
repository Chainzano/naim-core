"""Check the real role-verifier launch boundary without Docker or model code."""
import ast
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


class ShippedRuntimeReadabilityTests(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory()
        self.addCleanup(self.temporary.cleanup)
        self.runtime = Path(self.temporary.name) / "runtime"
        (self.runtime / "infer/templates").mkdir(parents=True)
        (self.runtime / "bin/runtime-libs").mkdir(parents=True)
        (self.runtime / "infer/runtime-profiles.json").write_text('{"profiles":{"generic":{}}}')
        (self.runtime / "infer/templates/model.jinja").write_text("synthetic-template")
        (self.runtime / "bin/runtime-libs/library.so").write_bytes(b"synthetic-library")
        for relative in ("infer/entrypoint.sh", "infer/inferctl.sh", "bin/naim-inferctl"):
            path = self.runtime / relative
            path.write_text("synthetic-program")
            path.chmod(0o755)
        # Exercise the function shipped in the real container probe, without
        # executing its fixed-role main program on the unit-test host.
        body = SCRIPT.read_text().split("<<'PY'\n", 1)[1].rsplit("\nPY", 1)[0]
        tree = ast.parse(body)
        function = next(node for node in tree.body
                        if isinstance(node, ast.FunctionDef) and node.name == "verify_runtime_files")
        namespace = {"Path": Path, "os": os, "json": json}
        exec(compile(ast.Module(body=[function], type_ignores=[]), str(SCRIPT), "exec"), namespace)
        self.verify = namespace["verify_runtime_files"]

    def test_readable_inputs_pass_without_repair_or_content_change(self):
        paths = list(self.runtime.rglob("*"))
        before = {path: path.stat() for path in paths}
        self.verify(self.runtime)
        for path, old in before.items():
            current = path.stat()
            self.assertEqual((current.st_uid, current.st_gid, current.st_mode, current.st_mtime_ns),
                             (old.st_uid, old.st_gid, old.st_mode, old.st_mtime_ns))

    def test_missing_or_invalid_shipped_profiles_are_rejected(self):
        path = self.runtime / "infer/runtime-profiles.json"
        path.unlink()
        with self.assertRaises(FileNotFoundError):
            self.verify(self.runtime)
        path.write_text("invalid-json")
        with self.assertRaises(json.JSONDecodeError):
            self.verify(self.runtime)

    def test_entrypoint_and_native_binary_require_execute_permission(self):
        for relative in ("infer/entrypoint.sh", "infer/inferctl.sh", "bin/naim-inferctl"):
            with self.subTest(path=relative):
                path = self.runtime / relative
                path.chmod(0o644)
                with self.assertRaises(AssertionError):
                    self.verify(self.runtime)
                self.assertEqual(path.stat().st_mode & 0o777, 0o644)
                path.chmod(0o755)

    @unittest.skipIf(os.geteuid() == 0, "requires the non-root file-access fixture")
    def test_unreadable_sources_and_unsearchable_directories_are_rejected(self):
        for relative, mode in (("infer/runtime-profiles.json", 0), ("infer/templates", 0o600),
                               ("bin/runtime-libs/library.so", 0)):
            with self.subTest(path=relative):
                path = self.runtime / relative
                old = path.stat().st_mode & 0o777
                try:
                    path.chmod(mode)
                    with self.assertRaises((AssertionError, PermissionError)):
                        self.verify(self.runtime)
                    self.assertEqual(path.stat().st_mode & 0o777, mode)
                finally:
                    path.chmod(old)


if __name__ == "__main__":
    unittest.main()

"""Isolated release contexts must not duplicate large completed native files."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[1] / "scripts/stage-runtime-artifact.sh"


class RuntimeArtifactStagingTests(unittest.TestCase):
    def test_file_and_cef_directory_preserve_bytes_modes_and_links(self):
        for mode in ["copy", "hardlink"]:
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                source = root / "native"
                source.mkdir()
                binary = source / "runtime"
                binary.write_bytes(b"completed-native-artifact")
                binary.chmod(0o755)
                (source / "locales").mkdir()
                (source / "locales/en.pak").write_bytes(b"locale-resource")
                (source / "runtime-link").symlink_to("runtime")
                stage = root / "context"
                stage.mkdir()
                environment = {**os.environ, "NAIM_RUNTIME_ARTIFACT_STAGING": mode}
                subprocess.run(["bash", str(SCRIPT), str(source), str(stage)],
                               env=environment, check=True, capture_output=True)
                staged = stage / "native/runtime"
                self.assertEqual(staged.read_bytes(), binary.read_bytes())
                self.assertEqual(staged.stat().st_mode & 0o777, 0o755)
                self.assertEqual((stage / "native/locales/en.pak").read_bytes(), b"locale-resource")
                self.assertEqual(os.readlink(stage / "native/runtime-link"), "runtime")
                self.assertEqual(staged.stat().st_ino == binary.stat().st_ino, mode == "hardlink")
                subprocess.run(["bash", str(SCRIPT), str(binary), str(stage / "single")],
                               env=environment, check=True, capture_output=True)
                self.assertEqual((stage / "single").read_bytes(), binary.read_bytes())
                shutil.rmtree(stage)
                self.assertEqual(binary.read_bytes(), b"completed-native-artifact")
                self.assertEqual(binary.stat().st_mode & 0o777, 0o755)

    def test_unknown_mode_fails_without_staging(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "input"
            source.write_bytes(b"input")
            result = subprocess.run(["bash", str(SCRIPT), str(source), str(root / "output")],
                env={**os.environ, "NAIM_RUNTIME_ARTIFACT_STAGING": "unknown"}, capture_output=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((root / "output").exists())


if __name__ == "__main__":
    unittest.main()

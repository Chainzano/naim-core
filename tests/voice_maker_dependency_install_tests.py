"""Run the actual dependency recipe shell and exercise pip constraints."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
import zipfile

REPO = Path(__file__).resolve().parents[1]
RECIPE = REPO / "runtime/voice-maker-deps/Dockerfile.in"


def recipe_shell():
    """Join the package RUN layers of the recipe into one shell script.

    The recipe installs PyTorch, the vLLM packages, and the server packages in
    separate layers. A subshell for each layer keeps its variables apart, as in
    a build. Mount options and the apt layers are not part of the test.
    """
    instructions, current = [], ""
    for line in RECIPE.read_text().splitlines():
        if not current and (not line.strip() or line.lstrip().startswith("#")):
            continue
        if line.endswith("\\"):
            current += line[:-1]
            continue
        instructions.append(current + line)
        current = ""
    bodies = []
    for instruction in instructions:
        if not instruction.startswith("RUN "):
            continue
        body = instruction[4:].strip()
        while body.startswith("--mount="):
            body = body.split(None, 1)[1]
        if "apt-get" not in body:
            bodies.append(f"(\n{body}\n)")
    return "\n".join(["set -e", *bodies])


class VoiceMakerDependencyInstallTests(unittest.TestCase):
    def run_recipe(self, backend="cuda", offline=False, fail_extra=False,
                   fail_torch=False, local_vllm=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            wheels = root / "wheels"
            wheels.mkdir()
            (wheels / "fixture.whl").touch()
            (wheels / "vllm-fixture.whl").touch()
            record = root / "calls.jsonl"
            constraint = root / "constraints.txt"
            # Only metadata lookup is simulated. The recipe's exact Python
            # expression writes the real constraints file.
            (root / "sitecustomize.py").write_text(
                "import importlib.metadata as m,os\n"
                "original = m.version\n"
                "m.version = lambda name: os.environ['FIXTURE_TORCH_VERSION'] if name in "
                "('torch', 'torchaudio') else original(name)\n")
            recorder = root / "record.py"
            recorder.write_text(
                "import json,os,sys\n"
                "row = {'event':sys.argv[1], "
                "'offline':os.environ.get('NAIM_TORCH_NO_INDEX'), "
                "'validate':os.environ.get('NAIM_TORCH_VALIDATE_ONLY')}\n"
                "with open(os.environ['CALLS'],'a') as f: f.write(json.dumps(row)+'\\n')\n"
                "if row['event']=='torch' and row['validate']!='1' and "
                "os.environ['FAIL_TORCH']=='1': raise SystemExit(17)\n")
            installer = root / "install-torch.sh"
            installer.write_text(f"#!/bin/bash\nset -e\npython3 '{recorder}' torch\n")
            contract = root / "contract.py"
            # The final script has no argv. Supply the event in this wrapper.
            contract.write_text("import sys\nsys.argv.append('contract')\n"
                                + f"exec(compile(open({str(recorder)!r}).read(), 'record.py', 'exec'))\n")
            python = root / "python3"
            python.write_text(
                "#!" + sys.executable + "\n"
                "import json,os,pathlib,sys\n"
                "if sys.argv[1:4] == ['-m','pip','install']:\n"
                "    path=os.environ.get('PIP_CONSTRAINT')\n"
                "    row={'event':'pip','args':sys.argv[1:],"
                "'constraints':pathlib.Path(path).read_text() if path else None}\n"
                "    with open(os.environ['CALLS'],'a') as f: f.write(json.dumps(row)+'\\n')\n"
                "    raise SystemExit(23 if os.environ['FAIL_EXTRA']=='1' else 0)\n"
                "if sys.argv[1:2] == ['-c'] and 'snapshot_download' in sys.argv[2]:\n"
                "    with open(os.environ['CALLS'],'a') as f: "
                "f.write(json.dumps({'event':'model','args':sys.argv[1:]})+'\\n')\n"
                "    raise SystemExit(0)\n"
                "os.execv(sys.executable,[sys.executable]+sys.argv[1:])\n")
            python.chmod(0o755)
            body = recipe_shell()
            body = body.replace("/runtime/validation/install-torch-backend.sh", str(installer))
            body = body.replace("/runtime/voice-maker-deps/voice_maker_deps_contract.py", str(contract))
            body = body.replace("/tmp/voice-maker-torch-constraints.txt", str(constraint))
            body = body.replace("/tmp/voice-maker-torch-packages.txt", str(root / "packages.txt"))
            env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ["PATH"],
                       PYTHONPATH=str(root), CALLS=str(record),
                       NAIM_RUNTIME_BACKEND=backend, NAIM_TORCH_PACKAGES="",
                       NAIM_TORCH_CUDA_PACKAGES="torch==2.11.0+cu130 torchaudio==2.11.0+cu130",
                       NAIM_TORCH_CPU_PACKAGES="torch==2.10.0 torchaudio==2.10.0",
                       NAIM_TORCH_ROCM_PACKAGES="torch==2.10.0+rocm7.1 torchaudio==2.10.0+rocm7.1",
                       VOICE_MAKER_TORCH_NO_INDEX="1",
                       VOICE_MAKER_PIP_NO_INDEX="1" if offline else "0",
                       VOICE_MAKER_PIP_FIND_LINKS=str(wheels), VLLM_VERSION="0.26.0",
                       VOICE_MAKER_VLLM_OMNI_REVISION="v0.26.0",
                       VLLM_BACKEND_WHEEL="vllm-fixture.whl" if local_vllm else "",
                       FIXTURE_TORCH_VERSION={"cuda": "2.11.0+cu130", "rocm": "2.10.0+rocm7.1"}.get(backend, "2.10.0"),
                       FAIL_EXTRA="1" if fail_extra else "0",
                       FAIL_TORCH="1" if fail_torch else "0")
            env.pop("NAIM_TORCH_VALIDATE_ONLY", None)
            result = subprocess.run(["bash", "-c", body], env=env, capture_output=True,
                                    text=True, timeout=20)
            calls = [json.loads(line) for line in record.read_text().splitlines()]
            return result, calls

    def test_torch_cache_does_not_disable_extra_index(self):
        for backend, local in [("cuda", False), ("vulkan", True)]:
            with self.subTest(backend=backend, local=local):
                result, calls = self.run_recipe(backend=backend, local_vllm=local)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual([row["event"] for row in calls],
                                 ["torch", "pip", "torch", "pip", "model", "contract"])
                self.assertEqual(calls[0]["offline"], "1")
                version = {"cuda": "2.11.0+cu130"}.get(backend, "2.10.0")
                # The server packages must not change the validated PyTorch.
                for call in (calls[1], calls[3]):
                    self.assertNotIn("--no-index", call["args"])
                    self.assertIn("--find-links", call["args"])
                    self.assertEqual(call["constraints"],
                                     f"torch=={version}\ntorchaudio=={version}\n")
                self.assertEqual(calls[2]["validate"], "1")
                for package in ("aiohttp==3.14.3", "silero-vad==6.2.3", "onnxruntime==1.30.0"):
                    self.assertIn(package, calls[3]["args"])

    def test_backend_without_vllm_fails_before_extras(self):
        # Voice Maker runs Qwen3-TTS on vLLM-Omni; there is no fallback engine.
        for backend in ("rocm", "vulkan"):
            with self.subTest(backend=backend):
                result, calls = self.run_recipe(backend=backend, local_vllm=False)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("Voice Maker needs vLLM", result.stderr)
                self.assertEqual([row["event"] for row in calls], ["torch"])

    def test_explicit_full_offline_is_preserved(self):
        result, calls = self.run_recipe(offline=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        for call in (calls[1], calls[3]):
            self.assertIn("--no-index", call["args"])

    def test_extra_failure_stops_before_validation_or_contract(self):
        result, calls = self.run_recipe(fail_extra=True)
        self.assertEqual(result.returncode, 23, result.stderr)
        self.assertEqual([row["event"] for row in calls], ["torch", "pip"])

    def test_torch_failure_stops_before_extras(self):
        result, calls = self.run_recipe(fail_torch=True)
        self.assertEqual(result.returncode, 17, result.stderr)
        self.assertEqual([row["event"] for row in calls], ["torch"])

    def test_actual_pip_constraints_cover_target_and_build_isolation(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            for version in ("2.0", "3.0"):
                wheel = root / f"torch-{version}-py3-none-any.whl"
                info = f"torch-{version}.dist-info/"
                with zipfile.ZipFile(wheel, "w") as archive:
                    archive.writestr(info + "METADATA",
                                     f"Metadata-Version: 2.1\nName: torch\nVersion: {version}\n")
                    archive.writestr(info + "WHEEL",
                                     "Wheel-Version: 1.0\nRoot-Is-Purelib: true\nTag: py3-none-any\n")
                    archive.writestr(info + "RECORD", "")
            constraints = root / "constraints.txt"
            constraints.write_text("torch==2.0\n")
            env = dict(os.environ, PIP_CONSTRAINT=str(constraints),
                       PIP_DISABLE_PIP_VERSION_CHECK="1")
            for isolation in (False, True):
                for required, success in ((">=2", True), (">=3", False)):
                    with self.subTest(isolation=isolation, required=required):
                        command = [sys.executable, "-m", "pip", "download", "--no-index",
                                   "--find-links", str(root), "--dest", str(root / "out")]
                        if isolation:
                            source = root / "source"
                            source.mkdir(exist_ok=True)
                            (source / "pyproject.toml").write_text(
                                '[build-system]\nrequires=["torch' + required + '"]\n'
                                'build-backend="fixture_backend"\nbackend-path=["."]\n')
                            (source / "fixture_backend.py").write_text(
                                "import pathlib,zipfile\n"
                                "def build_wheel(wheel_directory,config_settings=None,metadata_directory=None):\n"
                                " p=pathlib.Path(wheel_directory)/'fixture_extra-1.0-py3-none-any.whl'\n"
                                " with zipfile.ZipFile(p,'w') as z:\n"
                                "  z.writestr('fixture_extra-1.0.dist-info/METADATA','Metadata-Version: 2.1\\nName: fixture-extra\\nVersion: 1.0\\n')\n"
                                "  z.writestr('fixture_extra-1.0.dist-info/WHEEL','Wheel-Version: 1.0\\nRoot-Is-Purelib: true\\nTag: py3-none-any\\n')\n"
                                "  z.writestr('fixture_extra-1.0.dist-info/RECORD','')\n"
                                " return p.name\n")
                            command.append(str(source))
                        else:
                            command.append("torch" + required)
                        result = subprocess.run(command, env=env, capture_output=True,
                                                text=True, timeout=30)
                        self.assertEqual(result.returncode == 0, success,
                                         result.stdout + result.stderr)
                        if not success:
                            self.assertIn("conflict", result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()

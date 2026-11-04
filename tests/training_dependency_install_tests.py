"""Exercise both actual Training recipe shells without packages or hardware."""
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]


def recipe_shell(path):
    lines = path.read_text().splitlines()
    index = next(i for i, line in enumerate(lines) if line.startswith("RUN "))
    body = lines[index][4:]
    while body.rstrip().endswith("\\"):
        index += 1
        body = body.rstrip()[:-1] + " " + lines[index]
    return re.sub(r"^(?:--mount=\S+\s*)+", "", body)


class TrainingDependencyInstallTests(unittest.TestCase):
    def run_recipe(self, final=False, fail_extra=False, fail_kenlm=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            record = root / "calls.jsonl"
            wheelhouse = root / "wheels"
            wheelhouse.mkdir()
            (wheelhouse / "fixture.whl").touch()
            pybind = root / "pybind"
            pybind.mkdir()
            (pybind / "pybind11Config.cmake").touch()
            (root / "sitecustomize.py").write_text(
                "import importlib.metadata as m\n"
                "original=m.version\n"
                "m.version=lambda name: '2.11.0+cu130' if name in "
                "('torch','torchaudio') else original(name)\n")
            helper = root / "record.py"
            helper.write_text(
                "import json,os,sys\n"
                "row={'event':sys.argv[1], 'validate':os.environ.get('NAIM_TORCH_VALIDATE_ONLY')}\n"
                "with open(os.environ['CALLS'],'a') as f: f.write(json.dumps(row)+'\\n')\n")
            installer = root / "torch.sh"
            installer.write_text(f"#!/bin/bash\npython3 '{helper}' torch\n")
            apt = root / "apt-get"
            apt.write_text(f"#!/bin/bash\npython3 '{helper}' apt-$1\n")
            apt.chmod(0o755)
            python = root / "python3"
            python.write_text(
                "#!" + sys.executable + "\n"
                "import json,os,pathlib,sys\n"
                "if sys.argv[1:3]==['-m','pip']:\n"
                "    extra=('-r' in sys.argv or 'transformers==5.19.0' in sys.argv)\n"
                "    kenlm=any('kpu/kenlm/archive/' in value for value in sys.argv)\n"
                "    row={'event':'pip','args':sys.argv[1:]}\n"
                "    if extra or kenlm:\n"
                "        row['constraints']=pathlib.Path(os.environ['PIP_CONSTRAINT']).read_text()\n"
                "    with open(os.environ['CALLS'],'a') as f: f.write(json.dumps(row)+'\\n')\n"
                "    failed=(extra and os.environ['FAIL_EXTRA']=='1') or (kenlm and os.environ['FAIL_KENLM']=='1')\n"
                "    raise SystemExit(23 if failed else 0)\n"
                "if sys.argv[1:3]==['-m','pybind11']:\n"
                "    print(os.environ['PYBIND_FIXTURE']); raise SystemExit(0)\n"
                "os.execv(sys.executable,[sys.executable]+sys.argv[1:])\n")
            python.chmod(0o755)
            recipe = REPO / ("runtime/training/Dockerfile" if final
                             else "runtime/training-deps/Dockerfile.in")
            body = recipe_shell(recipe)
            body = body.replace("/runtime/validation/install-torch-backend.sh", str(installer))
            body = body.replace("/tmp/naim-training-torch-constraints.txt", str(root / "pins.txt"))
            body = body.replace("/var/lib/apt/lists/*", str(root / "apt-lists") + "/*")
            env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ["PATH"],
                       PYTHONPATH=str(root), CALLS=str(record), PYBIND_FIXTURE=str(pybind),
                       NAIM_RUNTIME_BACKEND="cuda", NAIM_TORCH_PACKAGES="",
                       NAIM_TORCH_CUDA_PACKAGES="torch==2.11.0+cu130 torchaudio==2.11.0+cu130",
                       TRAINING_PIP_PACKAGES="torch torchaudio transformers==5.19.0",
                       TRAINING_PIP_EXTRA_ARGS="--extra-index-url https://fixture.invalid",
                       TRAINING_PIP_RETRIES="1", TRAINING_PIP_TIMEOUT="1",
                       TRAINING_PIP_FIND_LINKS=str(wheelhouse), TRAINING_PIP_NO_INDEX="1",
                       FAIL_EXTRA="1" if fail_extra else "0",
                       FAIL_KENLM="1" if fail_kenlm else "0")
            env.pop("PIP_CONSTRAINT", None)
            env.pop("NAIM_TORCH_VALIDATE_ONLY", None)
            result = subprocess.run(["bash", "-o", "pipefail", "-c", body],
                                    env=env, capture_output=True, text=True, timeout=20)
            calls = [json.loads(line) for line in record.read_text().splitlines()] if record.exists() else []
            return result, calls

    def test_dependency_and_speech_steps_preserve_exact_installed_pins(self):
        for final in (False, True):
            with self.subTest(final=final):
                result, calls = self.run_recipe(final=final)
                self.assertEqual(result.returncode, 0, result.stderr)
                extras = [row for row in calls if "constraints" in row]
                self.assertEqual(len(extras), 2 if final else 1)
                for row in extras:
                    self.assertEqual(row["constraints"],
                                     "torch==2.11.0+cu130\ntorchaudio==2.11.0+cu130\n")
                if not final:
                    self.assertIn("--no-index", extras[0]["args"])
                    self.assertNotIn("https://fixture.invalid", extras[0]["args"])
                    self.assertEqual([row["validate"] for row in calls
                                      if row["event"] == "torch"], [None, "1"])
                else:
                    self.assertTrue(any(row["event"] == "pip" and
                                        row["args"][2] == "check" for row in calls))

    def test_extra_failure_stops_before_validation_or_cleanup(self):
        for final in (False, True):
            with self.subTest(final=final):
                result, calls = self.run_recipe(final=final, fail_extra=True)
                self.assertEqual(result.returncode, 23, result.stderr)
                self.assertEqual(calls[-1]["event"], "pip")
                self.assertIn("constraints", calls[-1])
                self.assertFalse(any(row["event"] == "apt-purge" for row in calls))
                self.assertFalse(any(row.get("validate") == "1" for row in calls))

    def test_pinned_kenlm_failure_stops_before_speech_or_cleanup(self):
        result, calls = self.run_recipe(final=True, fail_kenlm=True)
        self.assertEqual(result.returncode, 23, result.stderr)
        self.assertIn("constraints", calls[-1])
        self.assertTrue(any('kpu/kenlm/archive/' in value for value in calls[-1]["args"]))
        self.assertFalse(any('-r' in row.get('args', []) for row in calls))
        self.assertFalse(any(row["event"] == "apt-purge" for row in calls))


if __name__ == "__main__":
    unittest.main()

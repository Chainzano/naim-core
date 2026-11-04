#!/usr/bin/env python3
"""Check installer index selection and backend refusal without downloads."""
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest
import zipfile

SCRIPT = Path(__file__).resolve().parents[1] / 'runtime/common/install-torch-backend.sh'


class TorchInstaller(unittest.TestCase):
    def test_target_platforms_select_intermediate_glibc_wheels(self):
        repo = SCRIPT.parents[2]
        for helper, arch in [(helper, arch)
                             for helper in ['naim_ci_vllm_wheelhouse_target_args',
                                            'naim_ci_voice_maker_wheelhouse_target_args']
                             for arch in ['x86_64', 'aarch64']]:
            with self.subTest(helper=helper, arch=arch), tempfile.TemporaryDirectory() as directory:
                root = Path(directory)
                for version, minor in [('1.0', 18), ('2.0', 24), ('3.0', 39), ('4.0', 40)]:
                    tag = f'py3-none-manylinux_2_{minor}_{arch}'
                    wheel = root / f'naim_platform_fixture-{version}-{tag}.whl'
                    info = f'naim_platform_fixture-{version}.dist-info/'
                    with zipfile.ZipFile(wheel, 'w') as archive:
                        archive.writestr(info + 'METADATA',
                                         f'Metadata-Version: 2.1\nName: naim-platform-fixture\nVersion: {version}\n')
                        archive.writestr(info + 'WHEEL',
                                         f'Wheel-Version: 1.0\nRoot-Is-Purelib: false\nTag: {tag}\n')
                        archive.writestr(info + 'RECORD', '')
                args = subprocess.check_output(['bash', '-c',
                    'source "$1"; "$2" "$3"',
                    'bash', str(repo / 'scripts/ci/buildhost-build-common.sh'),
                    helper,
                    'cp312-' + arch], text=True, timeout=10).splitlines()
                command = [sys.executable, '-m', 'pip', '--isolated',
                           '--disable-pip-version-check', 'download', '--no-index',
                           '--no-deps', '--only-binary=:all:', '--find-links', str(root),
                           '--dest', str(root / 'output'), *args]
                for version in ['1.0', '2.0', '3.0']:
                    accepted = subprocess.run([*command, 'naim-platform-fixture==' + version],
                                              capture_output=True, text=True, timeout=20)
                    self.assertEqual(accepted.returncode, 0, accepted.stderr)
                refused = subprocess.run([*command, 'naim-platform-fixture==4.0'],
                                         capture_output=True, text=True, timeout=20)
                self.assertNotEqual(refused.returncode, 0)
                self.assertIn('No matching distribution', refused.stderr)

    def test_training_wheelhouse_contains_the_runtime_package_set(self):
        for backend in ("cpu", "cuda", "rocm"):
            self.check_training_cache(backend)

    def test_index_lookup_handles_shared_cpu_vulkan_case(self):
        helper = SCRIPT.parents[2] / 'scripts/ci/buildhost-build-common.sh'
        for backend, suffix in [('cpu', 'cpu'), ('vulkan', 'cpu'),
                                ('cuda', 'cu130'), ('rocm', 'rocm7.1')]:
            with self.subTest(backend=backend):
                result = subprocess.check_output(
                    ['bash', '-c', 'source "$1"; naim_ci_torch_index_url "$2" "$3"',
                     'bash', str(helper), str(SCRIPT), backend], text=True)
                self.assertEqual(result.strip(), 'https://download.pytorch.org/whl/' + suffix)

    def check_training_cache(self, backend):
        repo = SCRIPT.parents[2]
        with self.subTest(backend=backend), tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            # The CI helper now reads the package list from the Dockerfile
            # template, so the fixture repo must carry the real template.
            recipe = repo / 'runtime/training-deps/Dockerfile.in'
            (root / 'runtime/training-deps').mkdir(parents=True)
            shutil.copy2(recipe, root / 'runtime/training-deps/Dockerfile.in')
            (root / "runtime/common").mkdir()
            shutil.copy2(SCRIPT, root / "runtime/common/install-torch-backend.sh")
            shim = root / 'python3'
            shim.write_text('#!' + sys.executable + '\n'
                            'import json,os,sys\n'
                            'if sys.argv[1:3] == ["-m","pip"]:\n'
                            '    with open(os.environ["PIP_RECORD"],"w") as f: json.dump(sys.argv[1:],f)\n'
                            'else: os.execv(sys.executable,[sys.executable]+sys.argv[1:])\n')
            shim.chmod(0o700)
            env = {k: v for k, v in os.environ.items()
                   if not k.startswith('NAIM_TRAINING_')}
            env.update(PATH=str(root) + os.pathsep + os.environ['PATH'],
                       PIP_RECORD=str(root / 'pip.json'),
                       NAIM_PYTHON_WHEELHOUSE_ROOT=str(root / 'wheels'),
                       NAIM_ENABLE_CUDA='ON' if backend == 'cuda' else 'OFF',
                       NAIM_ENABLE_ROCM='ON' if backend == 'rocm' else 'OFF')
            result = subprocess.run(['bash', '-c', '''
source "$1"
naim_ci_ensure_writable_dir() { :; }
naim_ci_training_wheelhouse_python_tag() { echo cp312; }
naim_ci_vllm_wheelhouse_target_args() { :; }
naim_ci_prepare_training_python_wheelhouse "$2"
''', 'bash', str(repo / 'scripts/ci/buildhost-build-common.sh'), str(root)],
                                    env=env, capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stderr)
            downloaded = json.loads((root / 'pip.json').read_text())
            recipe = (repo / 'runtime/training-deps/Dockerfile.in').read_text()
            declared = next(line for line in recipe.splitlines()
                            if line.startswith('ARG TRAINING_PIP_PACKAGES='))
            required = shlex.split(declared.split('=', 1)[1])[0].split()
            self.assertIn('torchaudio', required)
            for package in required:
                self.assertIn(package, downloaded)
            selected = next(line for line in recipe.splitlines()
                            if line.startswith('ARG NAIM_TORCH_' + backend.upper() + '_PACKAGES='))
            for requirement in shlex.split(selected.split('=', 1)[1])[0].split():
                self.assertIn(requirement, downloaded)
            index = {'cpu': 'cpu', 'cuda': 'cu130', 'rocm': 'rocm7.1'}[backend]
            self.assertIn('https://download.pytorch.org/whl/' + index, downloaded)
            destination = downloaded[downloaded.index('--dest') + 1]
            self.assertEqual(Path(destination).name, 'training-' + backend)

    def run_installer(self, backend, actual=None, offline=False, validate=False):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            shim = root / 'python3'
            shim.write_text('''#!/usr/bin/env python3
import json, os, sys
if sys.argv[1:3] == ['-m', 'pip']:
    with open(os.environ['PIP_RECORD'], 'w') as record:
        json.dump(sys.argv[3:], record)
else:
    os.execv(sys.executable, [sys.executable] + sys.argv[1:])
''')
            # The shim must invoke the real interpreter rather than itself.
            shim.write_text(shim.read_text().replace('#!/usr/bin/env python3', '#!' + sys.executable))
            shim.chmod(0o700)
            actual = actual or backend
            (root / 'torch.py').write_text(
                'from types import SimpleNamespace\nversion = SimpleNamespace(hip=%r, cuda=%r)\n' %
                ('7.1' if actual == 'rocm' else None,
                 '13.0' if actual == 'cuda' else None))
            env = dict(os.environ, PATH=str(root) + os.pathsep + os.environ['PATH'],
                       PYTHONPATH=str(root), PIP_RECORD=str(root / 'pip.json'),
                       NAIM_RUNTIME_BACKEND=backend,
                       NAIM_TORCH_NO_INDEX='1' if offline else '0',
                       NAIM_TORCH_VALIDATE_ONLY='1' if validate else '0',
                       NAIM_TORCH_FIND_LINKS=str(root / 'empty-wheelhouse'))
            env.pop('NAIM_TORCH_PACKAGES', None)
            result = subprocess.run(['bash', str(SCRIPT)], env=env, capture_output=True,
                                    text=True, timeout=10)
            record = root / 'pip.json'
            return result, json.loads(record.read_text()) if record.exists() else []

    def test_indexes(self):
        # Vulkan resolves to the CPU index: there is no PyTorch Vulkan build.
        for backend, index in [('cpu', 'cpu'), ('cuda', 'cu130'), ('rocm', 'rocm7.1'),
                               ('vulkan', 'cpu')]:
            with self.subTest(backend=backend):
                result, args = self.run_installer(backend)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertIn('https://download.pytorch.org/whl/' + index, args)
                self.assertNotIn('--extra-index-url', args)
                self.assertNotIn('--no-index', args)

    def test_offline_empty_wheelhouse(self):
        for backend in ['cpu', 'cuda', 'rocm', 'vulkan']:
            result, args = self.run_installer(backend, offline=True)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn('--no-index', args)
            self.assertNotIn('--index-url', args)

    def test_wrong_backend_is_rejected(self):
        for backend, actual in [('rocm', 'cuda'), ('cuda', 'cpu'), ('cpu', 'rocm')]:
            result, _ = self.run_installer(backend, actual=actual)
            self.assertNotEqual(result.returncode, 0)

    def test_validation_does_not_install(self):
        result, args = self.run_installer('rocm', validate=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(args, [])

    def test_vulkan_accepts_cpu_build(self):
        # Vulkan images install the CPU PyTorch build; validation must pass.
        result, args = self.run_installer('vulkan')
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('https://download.pytorch.org/whl/cpu', args)
        with_cuda, _ = self.run_installer('vulkan', actual='cuda')
        self.assertNotEqual(with_cuda.returncode, 0)

    def test_unknown_pytorch_fails(self):
        result, args = self.run_installer('unknown')
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(args, [])


if __name__ == '__main__':
    unittest.main()

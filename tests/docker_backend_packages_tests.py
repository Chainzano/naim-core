"""Validate that backend package selection lives in the Dockerfile templates.

CMake keeps only build control (backend detection and base image selection).
The apt/pip package lists live in runtime/*/Dockerfile.in and are checked here:

* every ``@VAR@`` placeholder is defined in CMakeLists.txt;
* non-CUDA backends never receive NVIDIA/CUDA packages;
* Vulkan resolves to CPU PyTorch dependencies (no Vulkan PyTorch exists);
* the image hierarchy does not reinstall packages provided by the base.
"""
import os
import re
import shutil
from pathlib import Path
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[1]

# Installed by runtime/gpu-base for every backend; downstream images must not
# repeat them (backend-specific libraries arrive via the case statements).
GPU_BASE_PROVIDED = {"bash", "ca-certificates", "curl", "python3", "tini"}

DOWNSTREAM_APT_IMAGES = (
    "vllm-deps/Dockerfile.in",
    "training-deps/Dockerfile.in",
    "voice-maker-deps/Dockerfile.in",
    "voice-maker/Dockerfile.in",
    "voice/Dockerfile.in",
)


def read(relative):
    return (REPO / relative).read_text(encoding="utf-8")


def apt_packages(text):
    """Literal apt package names from every ``apt-get install`` list."""
    joined = re.sub(r"\\\n\s*", " ", text)
    packages = set()
    for segment in joined.split("&&"):
        if "apt-get install" not in segment:
            continue
        tokens = segment.split()
        for token in tokens[tokens.index("install") + 1:]:
            if token.startswith("-") or "${" in token:
                continue
            if token in ("rm",) or token.startswith("/var/lib/apt"):
                break
            packages.add(token)
    return packages


def case_value(text, branch, variable):
    """Value assigned to ``variable`` in a shell ``case`` branch.

    ``branch`` may contain alternates (``cpu|vulkan``); the pattern matches the
    whole alternate list, so pass the full list to avoid partial matches.
    """
    pattern = re.compile(
        r"^\s*" + re.escape(branch) + r"\)\s*" + re.escape(variable) + r"=(.*)",
        re.M,
    )
    match = pattern.search(text)
    if match is None:
        return None
    value = match.group(1)
    value = value.split(";;", 1)[0]
    return value.strip().strip('"')


class DockerBackendPackagesTests(unittest.TestCase):
    def test_placeholders_are_defined_in_cmake(self):
        cmake = read("CMakeLists.txt")
        templates = sorted((REPO / "runtime").glob("*/Dockerfile.in"))
        self.assertTrue(templates)
        for path in templates:
            text = path.read_text(encoding="utf-8")
            for variable in set(re.findall(r"@([A-Z_][A-Z0-9_]*)@", text)):
                defined = re.search(r"\b(?:set|option)\(\s*" + variable + r"\b", cmake)
                self.assertIsNotNone(
                    defined,
                    f"{path.parent.name}/Dockerfile.in uses @{variable}@ but CMake does not define it",
                )

        # Stale CMake package variables must stay removed.
        for removed in (
            "BACK_END_DEPENDS_LIST",
            "NAIM_VLLM_JIT_SYSTEM_PACKAGES",
            "NAIM_VOICE_MAKER_SYSTEM_INSTALL_COMMAND",
            "NAIM_VOICE_MAKER_TORCH_INSTALL_COMMAND",
            "NAIM_VOICE_MAKER_RUNTIME_INSTALL_COMMAND",
        ):
            self.assertNotIn(removed, cmake, f"stale CMake variable {removed}")

    def test_non_cuda_branches_get_no_nvidia_packages(self):
        checks = (
            ("runtime/gpu-base/Dockerfile.in", "naim_backend_packages"),
            ("runtime/vllm/Dockerfile.in", "naim_jit_packages"),
        )
        for relative, variable in checks:
            text = read(relative)
            for branch in re.findall(r"^\s*([A-Za-z0-9_|]+)\)\s*" + variable + r"=", text, re.M):
                value = case_value(text, branch, variable)
                self.assertIsNotNone(value, f"{relative}: branch {branch} has no value")
                if "cuda" not in branch.split("|"):
                    self.assertIsNone(
                        re.search(r"(?i)(cuda|nvidia)", value),
                        f"{relative}: branch {branch!r} selects NVIDIA/CUDA packages: {value!r}",
                    )

    def test_gpu_base_backend_selection(self):
        text = read("runtime/gpu-base/Dockerfile.in")
        self.assertIn("libibverbs1", case_value(text, "cuda", "naim_backend_packages"))
        vulkan = case_value(text, "vulkan", "naim_backend_packages")
        self.assertIn("libvulkan1", vulkan)
        self.assertIn("mesa-vulkan-drivers", vulkan)
        self.assertEqual(case_value(text, "rocm|cpu", "naim_backend_packages"), "")

    def test_naim_args_declared_after_from(self):
        # Build args declared before FROM only apply to the FROM line itself;
        # any later reference to the same variable is empty unless the ARG is
        # re-declared after FROM (the gpu-base NAIM_RUNTIME_BACKEND failure).
        dockerfiles = sorted(
            list((REPO / "runtime").glob("*/Dockerfile.in"))
            + list((REPO / "runtime").glob("*/Dockerfile"))
        )
        self.assertTrue(dockerfiles)
        for path in dockerfiles:
            lines = path.read_text(encoding="utf-8").splitlines()
            from_index = next(
                (i for i, line in enumerate(lines) if line.startswith("FROM")), None
            )
            if from_index is None:
                continue
            declared = set()
            for line in lines[from_index + 1:]:
                arg = re.match(r"^ARG\s+(NAIM_[A-Z0-9_]+)", line)
                if arg is not None:
                    declared.add(arg.group(1))
                    continue
                # A FROM line reads the global ARGs declared before the first FROM.
                if line.startswith("FROM"):
                    continue
                for reference in re.findall(r"\$[{(]?NAIM_[A-Z0-9_]+", line):
                    variable = reference.lstrip("${(")
                    self.assertIn(
                        variable,
                        declared,
                        f"{path.relative_to(REPO)}: ${{{variable}}} is used after FROM "
                        "without a post-FROM ARG declaration (empty at build time)",
                    )

    def test_dockerfiles_do_not_use_shell_heredocs(self):
        # The Dockerfile parser cannot continue a shell heredoc across line
        # breaks; the body would be parsed as unknown instructions (the
        # voice-maker-deps "unknown instruction: import" failure).
        dockerfiles = sorted(
            list((REPO / "runtime").glob("*/Dockerfile.in"))
            + list((REPO / "runtime").glob("*/Dockerfile"))
        )
        for path in dockerfiles:
            text = path.read_text(encoding="utf-8")
            self.assertIsNone(
                re.search(r"<<\s*['\"]?PY['\"]?", text),
                f"{path.relative_to(REPO)}: shell heredocs are not supported here; "
                "use a copied validation script instead",
            )

    def test_vulkan_uses_cpu_pytorch(self):
        for relative in ("runtime/vllm-deps/Dockerfile.in", "runtime/training-deps/Dockerfile.in"):
            text = read(relative)
            with self.subTest(relative=relative):
                self.assertEqual(
                    case_value(text, "cpu|vulkan", "naim_torch_packages"),
                    "${NAIM_TORCH_CPU_PACKAGES}",
                    f"{relative}: Vulkan must resolve to the CPU PyTorch packages",
                )
                # The CUDA vLLM image keeps the PyTorch build of its
                # upstream base image.
                self.assertEqual(
                    case_value(text, "cuda", "naim_torch_packages"),
                    "" if relative.startswith("runtime/vllm-deps/")
                    else "${NAIM_TORCH_CUDA_PACKAGES}",
                )
                self.assertEqual(
                    case_value(text, "rocm", "naim_torch_packages"),
                    "${NAIM_TORCH_ROCM_PACKAGES}",
                )
                cpu_arg = re.search(r'^ARG NAIM_TORCH_CPU_PACKAGES="([^"]*)"', text, re.M)
                self.assertIsNotNone(cpu_arg)
                self.assertNotIn("+cu", cpu_arg.group(1))
                self.assertNotIn("+rocm", cpu_arg.group(1))

        vllm_deps = read("runtime/vllm-deps/Dockerfile.in")
        self.assertIn(
            'if [[ "${NAIM_RUNTIME_BACKEND}" == rocm || "${NAIM_RUNTIME_BACKEND}" == cpu || "${NAIM_RUNTIME_BACKEND}" == vulkan ]]',
            vllm_deps,
            "Vulkan vLLM images need the CPU backend wheel like ROCm/CPU",
        )

    def test_cuda_vllm_uses_pinned_upstream_image(self):
        vllm_deps = read("runtime/vllm-deps/Dockerfile.in")
        # Each architecture has its own vLLM base image, pinned by digest: the
        # upstream AMD64 image has no SM120 kernels for the buildhost GPUs.
        for arch, repository in (("ARM64", "vllm/vllm-openai"),
                                 ("AMD64", "localhost/naim/vllm-openai-inkling")):
            pinned = re.search(
                rf"^ARG VLLM_CUDA_IMAGE_{arch}={re.escape(repository)}:[^@\s]+@sha256:[0-9a-f]{{64}}$",
                vllm_deps, re.M)
            self.assertIsNotNone(pinned, f"the {arch} CUDA base image must be pinned by digest")
            self.assertIn(f"FROM ${{VLLM_CUDA_IMAGE_{arch}}} AS vllm-cuda-{arch.lower()}",
                          vllm_deps)
            self.assertIn(f"{arch.lower()}) contract=\"${{VLLM_CUDA_CONTRACT_{arch}}}\"",
                          vllm_deps)
        self.assertIn("FROM vllm-cuda-${NAIM_VLLM_ARCH} AS vllm-base-cuda", vllm_deps)
        self.assertNotIn("${TARGETARCH}", vllm_deps,
                         "Docker 26 BuildKit does not set TARGETARCH for FROM")
        script = read("scripts/build-runtime-images.sh")
        self.assertIn('--build-arg "NAIM_VLLM_ARCH=amd64"', script)
        self.assertIn('--build-arg "NAIM_VLLM_ARCH=arm64"', script)
        self.assertIn("FROM vllm-base-@NAIM_RUNTIME_BACKEND@", vllm_deps)
        # tini comes from gpu-base, as in the other runtime images.
        self.assertIn("COPY --from=gpu-base /usr/bin/tini /usr/bin/tini", vllm_deps)
        self.assertNotIn("NAIM_TORCH_CUDA_PACKAGES", vllm_deps)
        self.assertIn("python3 /runtime/validation/naim_vllm_runtime_contract.py ${contract}",
                      vllm_deps)

        runtime = read("runtime/vllm/Dockerfile.in")
        self.assertEqual(case_value(runtime, "cuda", "naim_jit_packages"), "",
                         "python3-dev would install a second Python on the CUDA image")

        installer = read("runtime/common/install-torch-backend.sh")
        self.assertIn("cpu|vulkan) torch_index=", installer)
        self.assertNotIn("explicitly supported Vulkan implementation", installer)

    def test_downstream_images_do_not_reinstall_base_packages(self):
        for relative in DOWNSTREAM_APT_IMAGES:
            with self.subTest(relative=relative):
                packages = apt_packages(read("runtime/" + relative))
                overlap = packages & GPU_BASE_PROVIDED
                self.assertEqual(
                    overlap,
                    set(),
                    f"runtime/{relative} reinstalls packages provided by gpu-base: {sorted(overlap)}",
                )

    def test_voice_maker_deps_installs_backend_torch_and_conditional_vllm(self):
        text = read("runtime/voice-maker-deps/Dockerfile.in")
        # The image is layered on the backend GPU base image (not the vLLM
        # dependency image) and installs PyTorch itself.
        self.assertIn(
            "ARG VOICE_MAKER_DEPS_BASE_IMAGE=naim/gpu-base-runtime:dev", text)
        self.assertIn(
            "COPY runtime/common/install-torch-backend.sh "
            "/runtime/validation/install-torch-backend.sh", text)
        self.assertIn(
            "bash /runtime/validation/install-torch-backend.sh", text)
        for branch, packages in (
            ("cuda", "${NAIM_TORCH_CUDA_PACKAGES}"),
            ("rocm", "${NAIM_TORCH_ROCM_PACKAGES}"),
            ("cpu|vulkan", "${NAIM_TORCH_CPU_PACKAGES}"),
        ):
            self.assertEqual(
                case_value(text, branch, "naim_torch_packages"),
                packages,
                f"voice-maker-deps: backend {branch!r} must resolve to {packages}",
            )

        # vLLM comes from the wheelhouse when a backend wheel is provided and
        # from the pip index on CUDA; other backends fail the build.
        self.assertIn('"${VOICE_MAKER_PIP_FIND_LINKS}/${VLLM_BACKEND_WHEEL}"', text)
        self.assertIn('elif [[ "${NAIM_RUNTIME_BACKEND}" == "cuda" ]]', text)
        self.assertIn('"vllm==${VLLM_VERSION}"', text)
        self.assertIn("Voice Maker needs vLLM", text)
        self.assertNotIn("OmniVoice", text)

        # Dependency validation lives in a copied script (no shell heredocs).
        self.assertIn(
            "COPY runtime/voice-maker-deps/voice_maker_deps_contract.py "
            "/runtime/voice-maker-deps/voice_maker_deps_contract.py",
            text,
        )
        self.assertIn("python3 /runtime/voice-maker-deps/voice_maker_deps_contract.py", text)
        contract = read("runtime/voice-maker-deps/voice_maker_deps_contract.py")
        for fragment in (
            "import torch",
            "import vllm",
            '"vllm_omni"',
            "importlib.util.find_spec",
        ):
            self.assertIn(fragment, contract)
        self.assertNotIn("omnivoice", contract)

        build_script = read("scripts/build-runtime-images.sh")
        self.assertIn(
            '--build-arg "VOICE_MAKER_DEPS_BASE_IMAGE=${gpu_base_tag}"',
            build_script,
            "voice-maker-deps must be layered on the backend GPU base image",
        )
        self.assertIn(
            '--build-arg "VLLM_BACKEND_WHEEL=${NAIM_VLLM_BACKEND_WHEEL}"',
            build_script,
            "the backend vLLM wheel must be forwarded to the Voice Maker image",
        )

    def test_training_image_does_not_repin_dependency_stack(self):
        training = read("runtime/training/Dockerfile")
        install_lines = [line for line in training.splitlines() if "pip install" in line]
        self.assertTrue(install_lines)
        for line in install_lines:
            # peft/bitsandbytes and the rest of the stack come from the
            # training-python-deps image; only speech extras are installed here.
            self.assertNotIn("bitsandbytes", line)
            self.assertNotIn("peft", line)
        self.assertIn("requirements-speech.txt", training)

    def test_cmake_keeps_base_image_control(self):
        cmake = read("CMakeLists.txt")
        self.assertIn('set(DOCKER_GPU_BASE_IMAGE "nvidia/cuda:13.0.1-runtime-ubuntu24.04")', cmake)
        self.assertIn('set(DOCKER_GPU_BASE_IMAGE "${NAIM_ROCM_BASE_IMAGE}")', cmake)
        self.assertIn('set(NAIM_RUNTIME_BACKEND "cuda")', cmake)
        self.assertIn('set(NAIM_RUNTIME_BACKEND "vulkan")', cmake)
        self.assertIn('set(NAIM_RUNTIME_BACKEND "rocm")', cmake)

        # Every backend defaults to the 24.04 base shared by the ROCm/CUDA
        # vendor images on both image lines (base-runtime and gpu-base);
        # newer artifact build environments override DOCKER_BASE_IMAGE.
        self.assertIn('set(DOCKER_BASE_IMAGE "ubuntu:24.04" CACHE STRING', cmake)
        self.assertNotIn("ubuntu:26.04", cmake)
        self.assertIn('set(DOCKER_GPU_BASE_IMAGE "${NAIM_VULKAN_BASE_IMAGE}")', cmake)
        self.assertIn('set(DOCKER_BASE_IMAGE "${NAIM_VULKAN_BASE_IMAGE}")', cmake)

        # The voice module links backend libraries, so its default base is the
        # gpu-base image (the builder always passes the gpu base tag).
        voice_dockerfile = read("runtime/voice/Dockerfile.in")
        self.assertIn("ARG BASE_IMAGE=naim/gpu-base-runtime:dev", voice_dockerfile)
        self.assertNotIn("naim/base-runtime:dev", voice_dockerfile)

    @unittest.skipUnless(shutil.which("bash") and shutil.which("awk"), "requires Bash and awk")
    def test_training_entrypoint_preloads_hsa_only_on_tested_stack(self):
        dockerfile = read("runtime/training/Dockerfile")
        self.assertIn('if [ "$NAIM_RUNTIME_BACKEND" = rocm ]; then', dockerfile)
        self.assertIn('version("torch") != "2.10.0+rocm7.1"', dockerfile)
        self.assertIn('"/bin/bash", "/runtime/training/entrypoint.sh"', dockerfile)
        launcher = read("runtime/training/entrypoint.sh")
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = root / "entrypoint.sh"
            path.write_text(launcher
                            .replace("/runtime/training/.gfx1151-hsa-compat", '"$FIXTURE/compat"')
                            .replace("-c /dev/kfd", '-f "$FIXTURE/kfd"')
                            .replace("/sys/class/kfd/kfd/topology/nodes/*/properties", '"$FIXTURE"/nodes/*/properties'),
                            encoding="utf-8")
            env = dict(os.environ, FIXTURE=str(root))
            env.pop("LD_PRELOAD", None)
            node = root / "nodes" / "0"
            node.mkdir(parents=True)
            print_preload = ["-c", 'import os; print(os.environ.get("LD_PRELOAD", ""))']

            def preload(*args):
                result = subprocess.run(["bash", str(path), *args],
                                        env=env, capture_output=True, text=True, check=True, timeout=10)
                return result.stdout.strip()

            (node / "properties").write_text("gfx_target_version 110501\n", encoding="utf-8")
            self.assertEqual(preload("python3", *print_preload), "")
            (root / "compat").touch()
            self.assertEqual(preload("python3", *print_preload), "")
            (root / "kfd").touch()
            expected = "/opt/rocm-7.2.4/lib/libhsa-runtime64.so.1"
            self.assertEqual(preload("python3", *print_preload), expected)
            self.assertEqual(preload("timeout", "--signal=TERM", "--kill-after=5s", "1s",
                                     "python3", *print_preload), expected)
            self.assertEqual(preload("bash", "-c", 'printf "%s" "$LD_PRELOAD"'), "")
            other = root / "nodes" / "1"
            other.mkdir()
            (other / "properties").write_text("gfx_target_version 120001\n", encoding="utf-8")
            self.assertEqual(preload("python3", *print_preload), "")

    def test_training_image_builds_flashlight_with_a_local_toolchain(self):
        # flashlight-text is published only as an sdist and its C++ extensions
        # are compiled through CMake at image build time. The ubuntu base
        # images carry no compiler, so the training image must provide a
        # build toolchain itself. GPU images must retain Triton dependencies.
        dockerfile = read("runtime/training/Dockerfile")
        for package in ("build-essential", "cmake", "python3-dev"):
            self.assertIn(f"      {package} \\\n", dockerfile)
        for backend in ("cuda", "rocm"):
            self.assertIn(f"{backend}) apt-get install -y --no-install-recommends gcc libc6-dev python3-dev", dockerfile)
        self.assertIn("apt-get purge -y --autoremove build-essential cmake ;;", dockerfile)
        self.assertIn("cpu|vulkan) apt-get purge -y --autoremove build-essential cmake python3-dev", dockerfile)
        self.assertLess(dockerfile.rindex("apt-get purge"), dockerfile.index("check_compiler()"))
        self.assertIn("USE_KENLM=0", dockerfile)
        # The pybind11 CMake config must come from pip: the version fetched
        # from source by the flashlight build is rejected by CMake 4.
        self.assertIn("python3 -m pip install --break-system-packages --no-cache-dir pybind11==2.13.6 \\", dockerfile)
        self.assertIn('export pybind11_DIR="$(python3 -m pybind11 --cmakedir)"', dockerfile)
        self.assertIn('test -f "${pybind11_DIR}/pybind11Config.cmake"', dockerfile)
        requirements = read("runtime/training/requirements-speech.txt")
        self.assertIn("flashlight-text==0.0.7", requirements)

    def test_build_script_passes_backend_to_dependency_images(self):
        script = read("scripts/build-runtime-images.sh")
        for fragment in (
            'vllm_deps_build_args+=(--build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}")',
            'training_deps_build_args+=(--build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}")',
            'voice_maker_deps_build_args+=(--build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}")',
            '--build-arg "NAIM_RUNTIME_BACKEND=${runtime_backend}"',
        ):
            self.assertIn(fragment, script)
        self.assertNotIn("NAIM_GPU_BACKEND", script)
        self.assertNotIn('NAIM_ENABLE_VULKAN:-OFF}', script)

    def test_generated_dockerfiles_are_not_committed(self):
        for stale in ("runtime/gpu-base/Dockerfile", "runtime/vllm-deps/Dockerfile"):
            self.assertFalse(
                (REPO / stale).exists(),
                f"{stale} is generated from Dockerfile.in and must not be committed",
            )


if __name__ == "__main__":
    unittest.main()

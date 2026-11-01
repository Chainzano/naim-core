"""Real ELF dependency, loader and relocation checks for Linux release bundles."""
import os
import hashlib
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STAGE = ROOT / "scripts/stage-unicode-runtime.sh"
STAGE_EXECUTABLE = ROOT / "scripts/stage-native-executable.sh"
PATHS = ROOT / "cmake/runtime-library-paths.cmake"


@unittest.skipUnless(platform.system() == "Linux", "Linux ELF qualification")
class UnicodeRuntimeArtifacts(unittest.TestCase):
    def setUp(self):
        self.temporary = tempfile.TemporaryDirectory(prefix="naim-unicode-artifact-")
        self.addCleanup(self.temporary.cleanup)
        self.root = Path(self.temporary.name)
        self.environment = {key: value for key, value in os.environ.items()
                            if key not in {"LD_LIBRARY_PATH", "LD_PRELOAD", "LD_AUDIT"}}

    def run_tool(self, *arguments, check=True):
        return subprocess.run([str(arg) for arg in arguments], env=self.environment,
                              check=check, text=True, capture_output=True, timeout=60)

    def fixture(self):
        source = self.root / "source"
        source.mkdir()
        (source / "CMakeLists.txt").write_text(
            'cmake_minimum_required(VERSION 3.22)\nproject(unicode_fixture LANGUAGES CXX)\n'
            f'include("{PATHS.as_posix()}")\n'
            'find_package(ICU REQUIRED COMPONENTS uc)\n'
            'add_executable(unicode_fixture main.cpp)\n'
            'target_link_libraries(unicode_fixture PRIVATE ICU::uc)\n')
        (source / "main.cpp").write_text('''#include <unicode/normalizer2.h>
#include <unicode/unistr.h>
#include <iostream>
int main() {
  UErrorCode status = U_ZERO_ERROR;
  const auto* normalizer = icu::Normalizer2::getNFKCInstance(status);
  if (U_FAILURE(status)) return 2;
  icu::UnicodeString result;
  normalizer->normalize(icu::UnicodeString::fromUTF8("Ｆｏｏ"), result, status);
  if (U_FAILURE(status)) return 3;
  std::string text;
  result.toUTF8String(text);
  std::cout << text << '\\n';
}
''')
        build = self.root / "build"
        self.run_tool("cmake", "-S", source, "-B", build)
        self.run_tool("cmake", "--build", build, "--parallel", "2")
        return build / "unicode_fixture"

    def test_icu_and_its_data_resolve_inside_relocated_bundle(self):
        original = self.fixture()
        bundle = self.root / "bundle"
        bundle.mkdir()
        binary = bundle / "unicode_fixture"
        shutil.copy2(original, binary)
        libraries = bundle / "runtime-libs"
        self.run_tool("bash", STAGE, libraries, binary)
        self.assertEqual(self.run_tool(binary).stdout, "Foo\n")
        for name in libraries.iterdir():
            self.assertTrue(name.name.startswith("libicu") or name.name == ".naim-unicode-runtime")
            if name.is_symlink():
                self.assertFalse(Path(os.readlink(name)).is_absolute())
                self.assertEqual(name.resolve().parent, libraries)
            elif name.name.startswith("libicu"):
                self.assertEqual(self.run_tool("patchelf", "--print-rpath", name).stdout.strip(), "$ORIGIN")
        relocated = self.root / "relocated"
        bundle.rename(relocated)
        binary = relocated / binary.name
        self.assertEqual(self.run_tool(binary).stdout, "Foo\n")
        resolved = self.run_tool("ldd", binary).stdout
        icu = [line for line in resolved.splitlines() if "libicu" in line]
        self.assertGreaterEqual(len(icu), 2, resolved)
        for line in icu:
            self.assertIn(str(relocated / "runtime-libs"), line)
            self.assertNotIn("not found", line)

    def test_release_does_not_load_a_library_from_the_writable_build_path(self):
        build = self.root / "writable-build"
        bundle = self.root / "bundle"
        build.mkdir()
        (bundle / "runtime-libs").mkdir(parents=True)
        library = self.root / "library.cpp"
        main = self.root / "main.cpp"
        main.write_text('extern "C" int value();\nint main() { return value(); }\n')
        for destination, value in ((build, 17), (bundle / "runtime-libs", 0)):
            library.write_text(f'extern "C" int value() {{ return {value}; }}\n')
            self.run_tool("c++", "-fPIC", "-shared", library, "-Wl,-soname,libnaim_fixture.so",
                          "-o", destination / "libnaim_fixture.so")
        original = build / "fixture"
        self.run_tool("c++", main, "-L" + str(build), "-lnaim_fixture",
                      "-Wl,-rpath," + str(build), "-o", original)
        self.assertEqual(self.run_tool(original, check=False).returncode, 17)
        before = hashlib.sha256(original.read_bytes()).hexdigest()
        staged = bundle / "fixture"
        self.run_tool("bash", STAGE_EXECUTABLE, original, staged)
        relocated = self.root / "relocated"
        bundle.rename(relocated)
        self.assertEqual(self.run_tool(relocated / "fixture").returncode, 0)
        self.assertNotIn(str(build), self.run_tool("ldd", relocated / "fixture").stdout)
        self.assertEqual(hashlib.sha256(original.read_bytes()).hexdigest(), before)
        self.assertEqual(self.run_tool(original, check=False).returncode, 17)
        self.assertNotEqual(self.run_tool("bash", STAGE_EXECUTABLE, original,
                                         relocated / "fixture", check=False).returncode, 0)

    def test_release_uses_operator_ownership_and_executable_only_mode(self):
        source = self.root / "writable-build-artifact"
        shutil.copyfile("/bin/true", source)
        source.chmod(0o777)
        if os.geteuid() == 0:
            # The privileged installer must not retain the builder's owner.
            os.chown(source, 65534, 65534)
        before = source.stat()
        binary = self.root / "installed-artifact"
        self.run_tool("bash", STAGE_EXECUTABLE, source, binary)
        installed = binary.stat()
        self.assertEqual(installed.st_uid, os.geteuid())
        self.assertEqual(installed.st_gid, os.getegid())
        self.assertEqual(installed.st_mode & 0o7777, 0o755)
        self.assertEqual(source.stat().st_uid, before.st_uid)
        self.assertEqual(source.stat().st_mode, before.st_mode)
        self.assertEqual(self.run_tool(binary).returncode, 0)

    def test_missing_icu_fails_before_creating_bundle(self):
        binary = self.fixture()
        self.run_tool("patchelf", "--add-needed", "libicuMissing.so.999", binary)
        destination = self.root / "missing-runtime"
        result = self.run_tool("bash", STAGE, destination, binary, check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("libicuMissing.so.999", result.stderr)
        self.assertFalse(destination.exists())

    def test_existing_directory_is_not_overwritten(self):
        destination = self.root / "existing"
        destination.mkdir()
        marker = destination / "user-file"
        marker.write_bytes(b"keep exactly")
        result = self.run_tool("bash", STAGE, destination, "/bin/true", check=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(marker.read_bytes(), b"keep exactly")

    def test_binary_without_icu_has_no_copied_host_runtime(self):
        destination = self.root / "no-icu"
        self.run_tool("bash", STAGE, destination, "/bin/true")
        self.assertEqual([item.name for item in destination.iterdir()], [".naim-unicode-runtime"])


if __name__ == "__main__":
    unittest.main()

"""Compile and import a small Python extension without a model or GPU."""
import importlib.util
from pathlib import Path
import shutil
import subprocess
import sysconfig
import tempfile


def check_compiler():
    compiler = shutil.which("cc")
    if not compiler:
        raise RuntimeError("The HF CUDA runtime needs a C compiler for Triton")
    with tempfile.TemporaryDirectory(prefix="naim-compiler-check-") as temporary:
        root = Path(temporary)
        source = root / "compiler_check.c"
        source.write_text('''#include <Python.h>
#include <stdlib.h>
static struct PyModuleDef module = {
    PyModuleDef_HEAD_INIT, "naim_compiler_check", NULL, -1, NULL
};
PyMODINIT_FUNC PyInit_naim_compiler_check(void) {
    return PyModule_Create(&module);
}
''')
        target = root / ("naim_compiler_check" + sysconfig.get_config_var("EXT_SUFFIX"))
        subprocess.run([compiler, "-shared", "-fPIC", "-I" + sysconfig.get_path("include"),
                        str(source), "-o", str(target)], check=True, timeout=60)
        spec = importlib.util.spec_from_file_location("naim_compiler_check", target)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
    print("C compiler and Python extension load passed; no CUDA device was used")

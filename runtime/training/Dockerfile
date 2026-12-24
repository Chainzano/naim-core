# syntax=docker/dockerfile:1.7
ARG TRAINING_DEPS_IMAGE=naim/training-python-deps:dev
FROM ${TRAINING_DEPS_IMAGE}

ARG NAIM_RUNTIME_BACKEND=cuda
COPY runtime/training /runtime/training

# Speech-only extras. The shared training stack (peft, bitsandbytes, ...) is
# already installed by the training-python-deps base image.
# flashlight-text ships only as an sdist and compiles its C++ extensions with
# CMake, so a build toolchain is needed at image build time. It is installed
# for this step. GPU runtimes also need a C compiler and headers for Triton.
# pybind11 is preinstalled through pip and exposed via pybind11_DIR: the
# flashlight build would otherwise fetch pybind11 v2.10.3 from source, whose
# CMakeLists is rejected by CMake 4 (the ubuntu 26.04 base) and whose age
# makes it unreliable on Python 3.14.
RUN python3 -c 'import importlib.metadata as m, pathlib; pathlib.Path("/tmp/naim-training-torch-constraints.txt").write_text("".join(f"{name}=={m.version(name)}\n" for name in ("torch", "torchaudio")))' \
    && apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends --no-install-suggests \
      build-essential \
      cmake \
      python3-dev \
    && python3 -m pip install --break-system-packages --no-cache-dir pybind11==2.13.6 \
    && export pybind11_DIR="$(python3 -m pybind11 --cmakedir)" \
    && test -f "${pybind11_DIR}/pybind11Config.cmake" \
    && PIP_CONSTRAINT=/tmp/naim-training-torch-constraints.txt \
       python3 -m pip install --break-system-packages --no-cache-dir --no-deps \
         https://github.com/kpu/kenlm/archive/4cb443e60b7bf2c0ddf3c745378f76cb59e254e5.tar.gz \
    && PIP_CONSTRAINT=/tmp/naim-training-torch-constraints.txt USE_KENLM=0 \
       python3 -m pip install --break-system-packages --no-cache-dir -r /runtime/training/requirements-speech.txt \
    && case "$NAIM_RUNTIME_BACKEND" in \
         cuda) apt-get install -y --no-install-recommends gcc libc6-dev python3-dev \
               && apt-get purge -y --autoremove build-essential cmake ;; \
         rocm) apt-get install -y --no-install-recommends gcc libc6-dev python3-dev libdrm-common \
               && apt-get purge -y --autoremove build-essential cmake ;; \
         cpu|vulkan) apt-get purge -y --autoremove build-essential cmake python3-dev ;; \
         *) exit 1 ;; \
       esac \
    && python3 -m pip uninstall --break-system-packages -y pybind11 \
    && python3 -m pip check \
    && rm -rf /var/lib/apt/lists/*

# Check the final package set without a GPU or a warm cache.
RUN case "$NAIM_RUNTIME_BACKEND" in \
      cuda|rocm) cd /runtime/training && python3 -c 'from framework_compiler_check import check_compiler; check_compiler()' ;; \
    esac

# The ROCm 7.1 wheel needs the base HSA runtime on gfx1151 when this
# image uses ROCm 7.2.4. Enable the launcher only for that package pair.
RUN if [ "$NAIM_RUNTIME_BACKEND" = rocm ]; then \
      install -d /opt/amdgpu/share/libdrm \
      && if [ ! -r /opt/amdgpu/share/libdrm/amdgpu.ids ]; then \
           ln -s /usr/share/libdrm/amdgpu.ids /opt/amdgpu/share/libdrm/amdgpu.ids; \
         fi \
      && if [ -r /opt/rocm-7.2.4/lib/libhsa-runtime64.so.1 ] \
           && python3 -c 'from importlib.metadata import version; import sys; sys.exit(version("torch") != "2.10.0+rocm7.1")'; then \
           touch /runtime/training/.gfx1151-hsa-compat; \
         fi; \
    fi

WORKDIR /runtime
ENTRYPOINT ["/usr/bin/tini", "--", "/bin/bash", "/runtime/training/entrypoint.sh"]
CMD ["python3", "/runtime/training/runner.py", "--help"]

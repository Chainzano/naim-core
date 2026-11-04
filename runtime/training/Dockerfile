# syntax=docker/dockerfile:1.7
ARG TRAINING_DEPS_IMAGE=naim/training-python-deps:dev
FROM ${TRAINING_DEPS_IMAGE}

COPY runtime/training /runtime/training

# Speech-only extras. The shared training stack (peft, bitsandbytes, ...) is
# already installed by the training-python-deps base image.
# flashlight-text ships only as an sdist and compiles its C++ extensions with
# CMake, so a build toolchain is needed at image build time. It is installed
# for this step and purged afterwards to keep the runtime image slim.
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
    && apt-get purge -y --autoremove --no-install-recommends build-essential cmake python3-dev \
    && python3 -m pip uninstall --break-system-packages -y pybind11 \
    && python3 -m pip check \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /runtime
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["python3", "/runtime/training/runner.py", "--help"]

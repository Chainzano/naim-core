# syntax=docker/dockerfile:1.7
ARG TRAINING_DEPS_IMAGE=naim/training-python-deps:dev
FROM ${TRAINING_DEPS_IMAGE}

COPY runtime/training /runtime/training

RUN USE_KENLM=0 python3 -m pip install --break-system-packages --no-cache-dir -r /runtime/training/requirements-speech.txt bitsandbytes==0.50.2 peft==0.21.2

WORKDIR /runtime
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["python3", "/runtime/training/runner.py", "--help"]

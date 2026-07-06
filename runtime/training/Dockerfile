# syntax=docker/dockerfile:1.7
ARG TRAINING_DEPS_IMAGE=naim/training-python-deps:dev
FROM ${TRAINING_DEPS_IMAGE}

COPY runtime/training /runtime/training

WORKDIR /runtime
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["python3", "/runtime/training/runner.py", "--help"]

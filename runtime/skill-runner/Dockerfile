FROM debian:trixie-slim
# System Python 3.13, bubblewrap and the libseccomp bindings. The pinned skill
# libraries live in a virtual environment without the system packages, so a
# skill program sees only them.
RUN apt-get update \
    && apt-get install --yes --no-install-recommends \
        bubblewrap python3 python3-seccomp python3-venv util-linux \
    && rm -rf /var/lib/apt/lists/*
RUN groupadd --system --gid 18170 skillrunner \
    && useradd --system --uid 18170 --gid 18170 --no-create-home skillrunner
COPY runtime/skill-runner/requirements.txt /runtime/skill-runner/requirements.txt
RUN python3 -m venv /opt/naim-skill-venv \
    && /opt/naim-skill-venv/bin/pip install --no-cache-dir \
        -r /runtime/skill-runner/requirements.txt
COPY runtime/skill-runner /runtime/skill-runner
# Mount point of the cgroup2 file system of the call cgroups.
RUN mkdir -p /run/naim-cgroup
ENV PATH=/opt/naim-skill-venv/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
USER 18170:18170
WORKDIR /runtime/skill-runner
ENTRYPOINT ["/runtime/skill-runner/entrypoint.sh"]
CMD ["python3", "-m", "naim_skill_runner", "serve", "--host", "0.0.0.0", "--port", "18140"]

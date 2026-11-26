FROM python:3.13-slim-bookworm
RUN apt-get update \
    && apt-get install --yes --no-install-recommends bubblewrap \
    && rm -rf /var/lib/apt/lists/*
RUN groupadd --system --gid 18170 skillrunner \
    && useradd --system --uid 18170 --gid 18170 --no-create-home skillrunner
COPY runtime/skill-runner/requirements.txt /runtime/skill-runner/requirements.txt
RUN pip install --no-cache-dir -r /runtime/skill-runner/requirements.txt
COPY runtime/skill-runner /runtime/skill-runner
ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
USER 18170:18170
WORKDIR /runtime/skill-runner
ENTRYPOINT ["python3", "-m", "naim_skill_runner"]

FROM python:3.13-slim-bookworm
RUN groupadd --system --gid 18160 outbound \
    && useradd --system --uid 18160 --gid 18160 --no-create-home outbound
COPY runtime/egress /runtime/egress
# The operator runs the issuer provisioning in this image as root; the broker
# itself runs as user 18160 and never writes the issuer registry.
COPY scripts/configure-outbound-issuer.py /runtime/scripts/configure-outbound-issuer.py
RUN pip install --no-cache-dir -r /runtime/egress/requirements.txt
# Byte code of the broker modules: each reader worker imports them, and
# PYTHONDONTWRITEBYTECODE keeps it from writing a cache.
RUN python3 -m compileall -q /runtime/egress
ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
USER 18160:18160
WORKDIR /runtime/egress
ENTRYPOINT ["python3", "/runtime/egress/server.py"]

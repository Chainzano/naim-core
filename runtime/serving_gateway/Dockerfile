FROM python:3.13-slim-bookworm
RUN groupadd --system --gid 18161 serving \
    && useradd --system --uid 18161 --gid 18161 --no-create-home serving
COPY runtime/serving_gateway/requirements.txt /runtime/serving_gateway/requirements.txt
RUN pip install --no-cache-dir -r /runtime/serving_gateway/requirements.txt
COPY runtime/serving_gateway/policy.py runtime/serving_gateway/server.py /runtime/serving_gateway/
ENV PYTHONDONTWRITEBYTECODE=1 PYTHONUNBUFFERED=1
USER 18161:18161
WORKDIR /runtime/serving_gateway
ENTRYPOINT ["python3", "/runtime/serving_gateway/server.py"]

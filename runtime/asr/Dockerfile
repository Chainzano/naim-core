ARG ASR_DEPS_IMAGE=naim/training-runtime:dev
FROM ${ASR_DEPS_IMAGE}

COPY runtime/training /runtime/training
RUN python3 -m pip install --break-system-packages --no-cache-dir -r /runtime/training/requirements-speech.txt

ENV HOST=0.0.0.0 PORT=18140 VOICE_ASR_LANGUAGE=auto VOICE_BODY_LIMIT_BYTES=134217728
EXPOSE 18140
ENTRYPOINT ["/usr/bin/tini", "--"]
CMD ["python3", "/runtime/training/asr_server.py"]

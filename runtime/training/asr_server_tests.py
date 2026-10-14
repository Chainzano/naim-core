"""Check the Voice Listener HTTP contract without loading model weights."""
import io
import os
from pathlib import Path

import numpy as np
import soundfile as sf
from fastapi.testclient import TestClient

from asr_server import create_app


class Engine:
    artifact = Path("/models/ctc")
    config = {"languages": ["en", "ru"]}

    def transcribe(self, audio, language):
        assert np.isfinite(audio).all()
        return {"text": "test", "language": language, "samples": len(audio)}


def main():
    client = TestClient(create_app(Engine()))
    assert client.get("/health").json()["engine"] == "gemma-ctc"
    pcm = np.zeros(16000, dtype="<i2").tobytes()
    response = client.post("/v1/transcribe/pcm?language=ru", content=pcm)
    assert response.status_code == 200 and response.json()["language"] == "ru"
    assert client.post("/v1/transcribe/pcm", content=b"x").status_code == 422
    assert client.post("/v1/transcribe/pcm?sample_rate=8000", content=pcm).status_code == 422
    wav = io.BytesIO()
    sf.write(wav, np.zeros(8000), 8000, format="WAV")
    response = client.post("/v1/transcribe", files={"file": ("test.wav", wav.getvalue(), "audio/wav")},
                           data={"preferred_language": "russian"})
    assert response.status_code == 200 and response.json()["language"] == "ru"
    assert response.json()["samples"] == 16000
    response = client.post("/v1/transcribe/pcm", content=pcm, headers={"x-maglev-voice-language": "en"})
    assert response.json()["language"] == "en"
    os.environ["VOICE_BODY_LIMIT_BYTES"] = "4"
    assert client.post("/v1/transcribe/pcm", content=pcm).status_code == 413
    print("ok: CTC Voice Listener PCM, multipart, language and body limits")


if __name__ == "__main__":
    main()

import importlib.util
import json
import os
import pathlib
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer


REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
SERVER_PATH = REPO_ROOT / "runtime" / "voice-maker" / "server.py"


def load_server(model_path):
    os.environ["OMNIVOICE_MODEL_PATH"] = str(model_path)
    os.environ["NAIM_VOICE_MAKER_FAKE"] = "0"
    spec = importlib.util.spec_from_file_location("voice_maker_server_under_test", SERVER_PATH)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


def read_json(url):
    try:
        with urllib.request.urlopen(url, timeout=2) as response:
            return response.status, json.loads(response.read().decode("utf-8"))
    except urllib.error.HTTPError as error:
        return error.code, json.loads(error.read().decode("utf-8"))


class VoiceMakerServerTests(unittest.TestCase):
    def test_viseme_timeline_is_bounded_and_uses_audio_duration(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp) / "missing-omnivoice")
            samples = [0.0] * 24000
            timeline = server_module._viseme_timeline(
                {"language": "ru"}, "Здравствуй!", samples, 24000, 125
            )

            self.assertEqual(timeline["schema"], "maglev.voice.viseme.v1")
            self.assertEqual(timeline["offsetMs"], 125)
            self.assertEqual(timeline["durationMs"], 1000)
            self.assertGreater(len(timeline["cues"]), 0)
            self.assertLessEqual(len(timeline["cues"]), 256)
            self.assertEqual(timeline["cues"][0]["timeMs"], 0)
            previous_time_ms = -1
            for cue in timeline["cues"]:
                self.assertGreaterEqual(cue["timeMs"], 0)
                self.assertGreater(cue["timeMs"], previous_time_ms)
                self.assertGreater(cue["durationMs"], 0)
                self.assertLessEqual(cue["timeMs"] + cue["durationMs"], 1000)
                self.assertGreaterEqual(cue["mouthOpen"], 0.0)
                self.assertLessEqual(cue["mouthOpen"], 1.0)
                previous_time_ms = cue["timeMs"]

            server_module._phoneme_text = lambda _text, _language: "ab" * 600
            bounded = server_module._viseme_timeline(
                {"language": "en"}, "long", samples, 24000
            )
            self.assertEqual(len(bounded["cues"]), 256)
            self.assertLessEqual(
                bounded["cues"][-1]["timeMs"] + bounded["cues"][-1]["durationMs"],
                bounded["durationMs"],
            )

    def test_missing_model_reports_degraded_health(self):
        with tempfile.TemporaryDirectory() as temp:
            missing_model = pathlib.Path(temp) / "missing-omnivoice"
            server_module = load_server(missing_model)

            ready, detail, _ = server_module._readiness_probe(load_model=False)
            self.assertFalse(ready)
            self.assertIn("OMNIVOICE_MODEL_PATH does not exist", detail)

            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            thread.start()
            try:
                base = f"http://127.0.0.1:{httpd.server_port}"
                health_status, health_payload = read_json(base + "/health")
                self.assertEqual(health_status, 503)
                self.assertEqual(health_payload["status"], "degraded")
                self.assertFalse(health_payload["ready"])

                status_status, status_payload = read_json(base + "/v1/status")
                self.assertEqual(status_status, 200)
                self.assertEqual(status_payload["status"], "degraded")
                self.assertFalse(status_payload["ready"])
                self.assertIn("OMNIVOICE_MODEL_PATH does not exist", status_payload["error"])
            finally:
                httpd.shutdown()
                httpd.server_close()
                thread.join(timeout=2)

    def test_existing_model_directory_without_weights_reports_degraded_health(self):
        with tempfile.TemporaryDirectory() as temp:
            model_dir = pathlib.Path(temp) / "omnivoice"
            model_dir.mkdir()
            (model_dir / "config.json").write_text("{}", encoding="utf-8")
            server_module = load_server(model_dir)

            ready, detail, _ = server_module._readiness_probe(load_model=False)
            self.assertFalse(ready)
            self.assertIn("model.safetensors", detail)

            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            thread.start()
            try:
                status, payload = read_json(f"http://127.0.0.1:{httpd.server_port}/health")
                self.assertEqual(status, 503)
                self.assertEqual(payload["status"], "degraded")
                self.assertFalse(payload["ready"])
            finally:
                httpd.shutdown()
                httpd.server_close()
                thread.join(timeout=2)


if __name__ == "__main__":
    unittest.main()

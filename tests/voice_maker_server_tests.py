import http.client
import importlib.util
import io
import json
import os
import pathlib
import tempfile
import threading
import time
import unittest
import urllib.error
import urllib.request
from http.server import ThreadingHTTPServer
from unittest import mock


REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
SERVER_PATH = REPO_ROOT / "runtime" / "voice-maker" / "server.py"


def load_server(model_path, *, fake=False, prewarm=True, engine="omnivoice"):
    os.environ["NAIM_VOICE_MAKER_ENGINE"] = engine
    os.environ["OMNIVOICE_MODEL_PATH"] = str(model_path)
    os.environ["QWEN3_TTS_MODEL_PATH"] = str(model_path)
    os.environ["NAIM_VOICE_MAKER_LANGUAGE"] = "ru"
    os.environ["NAIM_VOICE_MAKER_FAKE"] = "1" if fake else "0"
    os.environ["NAIM_VOICE_MAKER_PREWARM"] = "1" if prewarm else "0"
    os.environ["NAIM_VOICE_MAKER_PREWARM_PROFILE"] = "representative"
    os.environ["QWEN3_TTS_ACTIVE_STREAM_WINDOW"] = "2"
    os.environ["QWEN3_TTS_MAX_NUM_SEQS"] = "4"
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
    def test_uploaded_qwen_voice_keeps_its_name_across_languages(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False, engine="qwen3-tts-vllm-omni"
            )
            server_module._cache_uploaded_voices({
                "uploaded_voices": [{"name": "my-cloned-voice"}]
            })
            for language in ("ru", "en", "de"):
                self.assertEqual(
                    server_module._voice_profile({"voice": "my-cloned-voice"}, language),
                    "my-cloned-voice",
                )
            self.assertEqual(
                server_module._voice_profile({"voice": "female-neutral-v1"}, "en"),
                "female-neutral-v1-en",
            )
            self.assertEqual(
                server_module._voice_profile({"voice": "female-neutral-v1-en"}, "ru"),
                "female-neutral-v1-ru",
            )

    def test_qwen_voice_delete_forwards_and_updates_cached_names(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False, engine="qwen3-tts-vllm-omni"
            )
            server_module._cache_uploaded_voices({
                "uploaded_voices": [{"name": "my-cloned-voice"}]
            })

            class Response(io.BytesIO):
                status = 200
                headers = {"Content-Type": "application/json"}

                def __enter__(self):
                    return self

                def __exit__(self, *_args):
                    return False

            calls = []

            def fake_urlopen(request, timeout):
                calls.append((request.full_url, request.get_method(), timeout))
                return Response(b'{"success":true}')

            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            thread.start()
            try:
                with mock.patch.object(server_module.urllib.request, "urlopen", fake_urlopen):
                    client = http.client.HTTPConnection("127.0.0.1", httpd.server_port, timeout=2)
                    client.request("DELETE", "/v1/audio/voices/my-cloned-voice")
                    response = client.getresponse()
                    status = response.status
                    payload = json.loads(response.read())
                    client.close()
                self.assertEqual(status, 200)
                self.assertTrue(payload["success"])
                self.assertEqual(calls[0][1], "DELETE")
                self.assertNotIn("my-cloned-voice", server_module._uploaded_voice_names)
            finally:
                httpd.shutdown()
                httpd.server_close()
                thread.join(timeout=2)

    def test_qwen_request_uses_fixed_language_voice_profile(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False, engine="qwen3-tts-vllm-omni"
            )

            payload = server_module._qwen_payload(
                {"language": "de", "voice_profile": "female-neutral-v1"},
                "Guten Tag.",
                True,
            )

            self.assertEqual(payload["language"], "German")
            self.assertEqual(payload["voice"], "female-neutral-v1-de")
            self.assertEqual(payload["task_type"], "Base")
            self.assertEqual(payload["response_format"], "pcm")
            self.assertTrue(payload["stream"])
            self.assertEqual(payload["stream_format"], "audio")

    def test_qwen_request_prefers_explicit_instructions_over_legacy_style(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False, engine="qwen3-tts-vllm-omni"
            )

            payload = server_module._qwen_payload(
                {
                    "language": "en",
                    "voice_profile": "female-bright-v2",
                    "instructions": "Use the selected profile without changing the speaker.",
                    "style": "Legacy style must not replace explicit instructions.",
                },
                "Hello.",
                True,
            )

            self.assertEqual(
                payload["instructions"],
                "Use the selected profile without changing the speaker.",
            )

    def test_qwen_rejects_auto_and_unsupported_languages(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False, engine="qwen3-tts-vllm-omni"
            )
            with self.assertRaisesRegex(ValueError, "explicit language"):
                server_module._qwen_payload({"language": "auto"}, "hello", False)
            with self.assertRaisesRegex(ValueError, "unsupported"):
                server_module._qwen_payload({"language": "uk"}, "Привіт", False)

    def test_qwen_raw_stream_closes_without_appending_json_after_backend_failure(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=False, prewarm=False, engine="qwen3-tts-vllm-omni"
            )

            class Response:
                status = 200

                def __init__(self):
                    self.read_count = 0

                def __enter__(self):
                    return self

                def __exit__(self, *_args):
                    return False

                def read1(self, _size):
                    self.read_count += 1
                    if self.read_count == 1:
                        return b"\x01\x00"
                    raise RuntimeError("stream failed")

            class StreamHandler:
                def __init__(self):
                    self.wfile = io.BytesIO()
                    self.close_connection = False

                def send_response(self, status):
                    self.status = status

                def send_header(self, _name, _value):
                    pass

                def end_headers(self):
                    pass

            server_module._backend_request = lambda *_args, **_kwargs: Response()
            handler = StreamHandler()
            server_module._proxy_openai_speech(
                handler,
                {
                    "input": "Проверка.",
                    "language": "ru",
                    "voice": "female-neutral-v1",
                    "response_format": "pcm",
                    "stream": True,
                },
            )

            self.assertEqual(handler.status, 200)
            self.assertTrue(handler.close_connection)
            self.assertEqual(handler.wfile.getvalue(), b"\x01\x00")
            self.assertEqual(server_module._model_error, "stream failed")

    def test_qwen_non_stream_response_does_not_change_first_pcm_metric(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=False, prewarm=False, engine="qwen3-tts-vllm-omni"
            )

            class Response(io.BytesIO):
                status = 200

                def __enter__(self):
                    return self

                def __exit__(self, *_args):
                    return False

            class Handler:
                def __init__(self):
                    self.wfile = io.BytesIO()

                def send_response(self, status):
                    self.status = status

                def send_header(self, _name, _value):
                    pass

                def end_headers(self):
                    pass

            server_module._backend_request = lambda *_args, **_kwargs: Response(b"\x01\x00")
            handler = Handler()
            server_module._proxy_openai_speech(
                handler,
                {
                    "input": "Проверка.",
                    "language": "ru",
                    "voice": "female-neutral-v1",
                    "response_format": "pcm",
                    "stream": False,
                },
            )

            self.assertEqual(handler.status, 200)
            self.assertEqual(handler.wfile.getvalue(), b"\x01\x00")
            metrics = server_module._runtime_metrics_snapshot()
            self.assertIsNone(metrics["first_pcm_ms"]["p95"])

    def test_speech_route_rejects_non_object_json(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False, engine="qwen3-tts-vllm-omni"
            )
            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            thread.start()
            request = urllib.request.Request(
                f"http://127.0.0.1:{httpd.server_port}/v1/audio/speech",
                data=b"[]",
                headers={"Content-Type": "application/json"},
                method="POST",
            )
            try:
                with self.assertRaises(urllib.error.HTTPError) as raised:
                    urllib.request.urlopen(request, timeout=2)
                self.assertEqual(raised.exception.code, 400)
                payload = json.loads(raised.exception.read().decode("utf-8"))
                self.assertEqual(payload["message"], "request body must be a JSON object")
            finally:
                httpd.shutdown()
                httpd.server_close()
                thread.join(timeout=2)

    def test_qwen_voice_profile_upload_is_forwarded_without_reencoding(self):
        with tempfile.TemporaryDirectory() as temp:
            model_dir = pathlib.Path(temp)
            (model_dir / "model-00001-of-00002.safetensors").write_bytes(b"test")
            server_module = load_server(
                model_dir, fake=False, prewarm=False, engine="qwen3-tts-vllm-omni"
            )

            class Headers:
                @staticmethod
                def get(_name, fallback=None):
                    return "application/json" if _name == "Content-Type" else fallback

            class Response(io.BytesIO):
                status = 200
                headers = Headers()

                def __enter__(self):
                    return self

                def __exit__(self, *_args):
                    return False

            calls = []

            def backend_raw_request(path, body, content_type, timeout=120):
                calls.append((path, body, content_type, timeout))
                return Response(b'{"success":true}')

            server_module._backend_raw_request = backend_raw_request
            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            thread.start()
            try:
                body = b"--test-boundary\r\nprofile-data\r\n--test-boundary--\r\n"
                request = urllib.request.Request(
                    f"http://127.0.0.1:{httpd.server_port}/v1/audio/voices",
                    data=body,
                    headers={"Content-Type": "multipart/form-data; boundary=test-boundary"},
                    method="POST",
                )
                with urllib.request.urlopen(request, timeout=2) as response:
                    payload = json.loads(response.read().decode("utf-8"))
                self.assertTrue(payload["success"])
                self.assertEqual(len(calls), 1)
                self.assertEqual(calls[0][0], "/v1/audio/voices")
                self.assertEqual(calls[0][1], body)
                self.assertEqual(calls[0][2], "multipart/form-data; boundary=test-boundary")
            finally:
                httpd.shutdown()
                httpd.server_close()
                thread.join(timeout=2)

    def test_qwen_first_start_stays_available_for_profile_provisioning(self):
        with tempfile.TemporaryDirectory() as temp:
            model_dir = pathlib.Path(temp)
            (model_dir / "model.safetensors").write_bytes(b"test")
            server_module = load_server(
                model_dir, fake=False, prewarm=True, engine="qwen3-tts-vllm-omni"
            )

            class Response(io.BytesIO):
                status = 200

                def __enter__(self):
                    return self

                def __exit__(self, *_args):
                    return False

            def backend_request(path, payload=None, timeout=120):
                del payload, timeout
                if path == "/v1/audio/voices":
                    return Response(b'{"voices":[],"uploaded_voices":[]}')
                if path == "/health":
                    return Response(b'{"status":"ok"}')
                self.fail("unexpected backend path: " + path)

            server_module._backend_request = backend_request
            server_module._run_prewarm()

            self.assertEqual(server_module._warmup_state, "awaiting_profiles")
            self.assertEqual(
                server_module._missing_voice_profiles,
                ["female-bright-v2-ru", "female-bright-v2-en", "female-bright-v2-de"],
            )
            ready, detail, _device = server_module._readiness_probe(load_model=False)
            self.assertTrue(ready)
            self.assertIn("Missing voice profiles", detail)

    def test_legacy_base64_synthesis_route_is_not_available(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp), fake=True, prewarm=False)
            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            thread.start()
            try:
                request = urllib.request.Request(
                    f"http://127.0.0.1:{httpd.server_port}/v1/synthesize",
                    data=b'{"text":"hello"}',
                    headers={"Content-Type": "application/json"},
                    method="POST",
                )
                with self.assertRaises(urllib.error.HTTPError) as context:
                    urllib.request.urlopen(request, timeout=2)
                self.assertEqual(context.exception.code, 404)
            finally:
                httpd.shutdown()
                httpd.server_close()
                thread.join(timeout=2)

    def test_qwen_profile_upload_rejects_an_oversized_body_before_proxying(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False, engine="qwen3-tts-vllm-omni"
            )
            server_module.MAX_PROFILE_UPLOAD_BYTES = 8
            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            thread.start()
            try:
                request = urllib.request.Request(
                    f"http://127.0.0.1:{httpd.server_port}/v1/audio/voices",
                    data=b"profile-data",
                    headers={"Content-Type": "multipart/form-data; boundary=test"},
                    method="POST",
                )
                with self.assertRaises(urllib.error.HTTPError) as context:
                    urllib.request.urlopen(request, timeout=2)
                self.assertEqual(context.exception.code, 413)
            finally:
                httpd.shutdown()
                httpd.server_close()
                thread.join(timeout=2)

    def test_prewarm_sets_loaded_readiness_state(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp), fake=True, prewarm=True)

            server_module._run_prewarm()

            self.assertEqual(server_module._warmup_state, "ready")
            self.assertIsNone(server_module._warmup_error)
            self.assertIsNotNone(server_module._warmup_duration_ms)
            self.assertEqual(
                [step["name"] for step in server_module._warmup_steps],
                ["short", "medium", "long", "concurrent-1", "concurrent-2"],
            )

    def test_runtime_metrics_report_latency_percentiles_and_capacity(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp), fake=True, prewarm=False)
            server_module._record_synthesis_metric(
                {
                    "status": "ok",
                    "queue_wait_ms": 12.0,
                    "first_pcm_ms": 210.0,
                    "rtf": 0.8,
                    "max_chunk_gap_ms": 90.0,
                }
            )

            metrics = server_module._runtime_metrics_snapshot()

            self.assertEqual(metrics["capacity"], 4)
            self.assertEqual(metrics["active_limit"], 2)
            self.assertEqual(metrics["requests_total"], 1)
            self.assertEqual(metrics["first_pcm_ms"]["p95"], 210.0)

    def test_request_capacity_queues_one_request_and_rejects_excess_load(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(
                pathlib.Path(temp), fake=True, prewarm=False,
                engine="qwen3-tts-vllm-omni",
            )
            server_module.MAX_SYNTHESIS_REQUESTS = 2
            server_module.ACTIVE_SYNTHESIS_LIMIT = 1
            server_module._request_slots = threading.BoundedSemaphore(2)
            server_module._active_slots = threading.BoundedSemaphore(1)
            release = threading.Event()
            active_started = threading.Event()

            def proxy(handler, _payload, _queue_wait_ms=0):
                active_started.set()
                release.wait(timeout=2)
                server_module._json_response(handler, 200, {"status": "ok"})

            server_module._proxy_openai_speech = proxy
            httpd = ThreadingHTTPServer(("127.0.0.1", 0), server_module.Handler)
            server_thread = threading.Thread(target=httpd.serve_forever, daemon=True)
            server_thread.start()
            url = f"http://127.0.0.1:{httpd.server_port}/v1/audio/speech"
            results = []

            def request():
                body = json.dumps({"input": "test", "language": "en"}).encode()
                http_request = urllib.request.Request(
                    url,
                    data=body,
                    headers={"Content-Type": "application/json"},
                    method="POST",
                )
                try:
                    with urllib.request.urlopen(http_request, timeout=3) as response:
                        results.append(response.status)
                except urllib.error.HTTPError as error:
                    results.append(error.code)

            first = threading.Thread(target=request)
            second = threading.Thread(target=request)
            try:
                first.start()
                self.assertTrue(active_started.wait(timeout=1))
                second.start()
                deadline = time.monotonic() + 1
                while time.monotonic() < deadline:
                    if server_module._runtime_metrics_snapshot()["queued"] == 1:
                        break
                    time.sleep(0.01)
                self.assertEqual(server_module._runtime_metrics_snapshot()["queued"], 1)
                request()
                self.assertIn(429, results)
            finally:
                release.set()
                first.join(timeout=3)
                second.join(timeout=3)
                httpd.shutdown()
                httpd.server_close()
                server_thread.join(timeout=2)

            self.assertEqual(sorted(results), [200, 200, 429])
            metrics = server_module._runtime_metrics_snapshot()
            self.assertEqual(metrics["active"], 0)
            self.assertEqual(metrics["queued"], 0)
            self.assertEqual(metrics["requests_rejected"], 1)

    def test_disabled_prewarm_is_ready_without_warmup(self):
        with tempfile.TemporaryDirectory() as temp:
            model_dir = pathlib.Path(temp) / "omnivoice"
            model_dir.mkdir()
            (model_dir / "model.safetensors").write_bytes(b"test")
            server_module = load_server(model_dir, prewarm=False)
            server_module._probe_required_device = lambda: "cuda"

            ready, detail, device = server_module._readiness_probe(load_model=False)

            self.assertTrue(ready)
            self.assertEqual(detail, "")
            self.assertEqual(device, "cuda")

    def test_generation_defaults_are_fast_and_deterministic(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp), fake=True, prewarm=False)

            kwargs = server_module._generation_kwargs({}, "hello")
            config = server_module._generation_config_payload({})

            self.assertEqual(kwargs["num_step"], 8)
            self.assertEqual(kwargs["position_temperature"], 0.0)
            self.assertEqual(kwargs["class_temperature"], 0.0)
            self.assertEqual(config["num_step"], 8)
            self.assertEqual(config["position_temperature"], 0.0)
            self.assertEqual(config["class_temperature"], 0.0)

    def test_request_can_override_generation_defaults(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp), fake=True, prewarm=False)
            payload = {
                "num_step": 24,
                "position_temperature": 1.25,
                "class_temperature": 0.5,
            }

            kwargs = server_module._generation_kwargs(payload, "hello")
            config = server_module._generation_config_payload(payload)

            for key, value in payload.items():
                self.assertEqual(kwargs[key], value)
                self.assertEqual(config[key], value)

    def test_synthesis_text_normalizes_time_date_and_numbers(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp), fake=True, prewarm=False)
            original = server_module._number_to_words
            server_module._number_to_words = lambda value, _language: "number" + str(value)
            try:
                normalized = server_module._synthesis_text(
                    {"language": "ru"},
                    "Сейчас 13:40:38, 2026-08-03.",
                )
            finally:
                server_module._number_to_words = original

            self.assertEqual(
                normalized,
                "Сейчас number13 часов number40 минут number38 секунд, number2026 number8 number3.",
            )

    def test_synthesis_text_normalization_can_be_disabled(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp), fake=True, prewarm=False)
            text = "It is 13:40."
            self.assertEqual(
                server_module._synthesis_text({"language": "en", "normalize_text": False}, text),
                text,
            )

    def test_request_validation_does_not_poison_runtime_readiness(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp) / "missing-omnivoice")

            def reject_request(_payload, _text):
                raise ValueError("unsupported voice instruction")

            server_module._generate_samples = reject_request
            server_module._model_error = None
            with self.assertRaisesRegex(ValueError, "unsupported voice instruction"):
                server_module._synthesize({"text": "hello", "format": "pcm_s16le"})
            self.assertIsNone(server_module._model_error)

    def test_successful_generation_clears_a_transient_model_error(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp) / "missing-omnivoice")
            server_module._model_error = "transient generation failure"
            server_module._generate_samples = lambda _payload, _text: ([0.0] * 240, 24000)

            response = server_module._synthesize(
                {"text": "hello", "format": "pcm_s16le"}
            )

            self.assertEqual(response["status"], "ok")
            self.assertIsNone(server_module._model_error)

    def test_runtime_generation_failure_degrades_readiness(self):
        with tempfile.TemporaryDirectory() as temp:
            server_module = load_server(pathlib.Path(temp) / "missing-omnivoice")

            def fail_runtime(_payload, _text):
                raise RuntimeError("CUDA execution failed")

            server_module._generate_samples = fail_runtime
            with self.assertRaisesRegex(RuntimeError, "CUDA execution failed"):
                server_module._synthesize({"text": "hello", "format": "pcm_s16le"})
            self.assertEqual(server_module._model_error, "CUDA execution failed")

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
            self.assertIn("Voice Maker model path does not exist", detail)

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
                self.assertIn("Voice Maker model path does not exist", status_payload["error"])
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

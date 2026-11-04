"""Safety contracts for desktop vision. No screenshot files are created."""
import base64
import json
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "runtime" / "desktop-vision"))
from protocol import MAX_BODY, request, response


def payload():
    header = b"\x89PNG\r\n\x1a\n" + struct.pack("!I", 13) + b"IHDR" + struct.pack("!II", 100, 50) + b"\x08\x02\x00\x00\x00" + b"\x00" * 4
    return {"requestId": "request", "deviceId": "device", "privacyEpoch": 2,
            "contextId": "context", "operation": "read", "query": "Read the visible message",
            "image": base64.b64encode(header).decode()}


class ProtocolTests(unittest.TestCase):
    def test_only_bytes_are_accepted_as_images(self):
        metadata, png = request(payload())
        self.assertNotIn("image", metadata)
        self.assertTrue(png.startswith(b"\x89PNG"))
        for value in ["file:///private/screen.png", "https://host/screen.png", "../screen.png"]:
            body = payload(); body["image"] = value
            with self.assertRaises(ValueError): request(body)

    def test_untrusted_fields_do_not_select_model_or_code(self):
        for key, value in [("model", "remote/model"), ("path", "/private"), ("trust_remote_code", True)]:
            body = payload(); body[key] = value
            with self.assertRaises(ValueError): request(body)

    def test_identity_epoch_and_size_limits(self):
        for key, value in [("privacyEpoch", True), ("privacyEpoch", 0), ("privacyEpoch", 2**64),
                           ("deviceId", "../other"), ("query", "x" * 4097), ("image", "a" * (MAX_BODY + 1))]:
            body = payload(); body[key] = value
            with self.assertRaises(ValueError): request(body)

    def test_decompression_dimensions_are_bounded_before_model(self):
        body = payload()
        image = bytearray(base64.b64decode(body["image"]))
        image[16:24] = struct.pack("!II", 100000, 100000)
        body["image"] = base64.b64encode(image).decode()
        with self.assertRaises(ValueError): request(body)

    def test_response_is_perception_data_not_an_action(self):
        expected = {"text": "A message", "targets": [{"label": "Send", "box": [0.1, 0.2, 0.3, 0.4]}]}
        self.assertEqual(response(json.dumps(expected)), expected)
        for extra in [{"command": "do something"}, {"click": [10, 20]}, {"tool_calls": []}]:
            with self.assertRaises(ValueError): response(json.dumps({**expected, **extra}))

    def test_invalid_or_nonfinite_boxes_are_rejected(self):
        for box in [[0, 0, 2, 1], [0.9, 0, 0.1, 1], [0, 0, 1], [0, 0, float("nan"), 1], [True, 0, 1, 1]]:
            with self.assertRaises(ValueError):
                response(json.dumps({"text": "", "targets": [{"label": "Send", "box": box}]}))

    def test_only_one_exact_json_fence_is_accepted(self):
        body = '{"text":"Synthetic message","targets":[]}'
        self.assertEqual(response("```json\n" + body + "\n```"), json.loads(body))
        for text in ["Result: " + body, "```python\n" + body + "\n```",
                     "```json\n" + body + "\n```\nMore", body + body,
                     "```json\n" + body + "\n```\n```json\n" + body + "\n```"]:
            with self.assertRaises(ValueError):
                response(text)

    def test_qwen_coordinates_use_one_explicit_scale(self):
        body = '{"text":"","targets":[{"label":"Send","box":[800,750,975,900]}]}'
        self.assertEqual(response(body, coordinate_scale=1000)["targets"][0]["box"],
                         [0.8, 0.75, 0.975, 0.9])
        with self.assertRaises(ValueError): response(body)


if __name__ == "__main__":
    unittest.main()

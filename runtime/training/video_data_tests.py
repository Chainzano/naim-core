"""Check encoded clip preparation without model or GPU execution."""
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import numpy as np

from executor_sdk import artifact
from executors.video import decode, frame_indices, inputs


class VideoDataTests(unittest.TestCase):
    def test_frame_sampling_covers_the_full_clip_and_rejects_invalid_counts(self):
        selected = frame_indices(40, 9)
        self.assertEqual((selected[0], selected[-1]), (0, 39))
        self.assertEqual(len(set(selected)), 9)
        for count, frames in [(8, 9), (40, 8), (40, 1)]:
            with self.subTest(count=count, frames=frames), self.assertRaises(ValueError):
                frame_indices(count, frames)

    @unittest.skipUnless(importlib.util.find_spec("decord") and importlib.util.find_spec("imageio_ffmpeg"),
                         "encoded video fixture runs in the video framework image")
    def test_encoded_clip_roundtrip_and_short_clip_failure(self):
        import imageio.v2 as imageio
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            frames = np.zeros((12, 80, 96, 3), dtype="uint8")
            for index in range(12): frames[index, :, :, 0] = index * 20
            imageio.mimwrite(source / "source.mp4", frames, fps=8, codec="libx264", quality=8)
            (source / "train.jsonl").write_text(json.dumps({"video": "source.mp4", "caption": "A red\nscene"}) + "\n")
            package = artifact("dataset", source)
            params = {"frames": 9, "height": 64, "width": 64, "fps": 8}
            action = root / "action"; action.mkdir()
            environment = {"NAIM_EXECUTOR_OUTPUT": str(action), "NAIM_EXECUTOR_ASSIGNMENT": "1",
                           "NAIM_TRAINING_JOB_ID": "encoded-video-inputs"}
            with patch.dict(os.environ, environment):
                prepared = inputs({"job_id": "encoded-video-inputs", "assignment_id": 1,
                                   "inputs": {"dataset": package}, "parameters": params, "output_root": str(action)})
                metadata = json.loads((Path(prepared["path"]) / "dataset.json").read_text())
                self.assertEqual(metadata["source_data_id"], package["sha256"])
                self.assertGreater(metadata["estimated_training_host_bytes"], 4 * 1024**3)
                folder = Path(prepared["path"])
                self.assertEqual((folder / "captions.txt").read_text(), "A red scene\n")
                decoded = decode({"video": "clip-000000000.mp4"}, prepared, params)
                self.assertEqual(decoded.shape, (9, 64, 64, 3))
                self.assertLess(float(decoded[0, :, :, 0].mean()), 10)
                self.assertGreater(float(decoded[-1, :, :, 0].mean()), 200)
                with self.assertRaisesRegex(ValueError, "select at most"):
                    decode({"video": "source.mp4"}, package, {**params, "frames": 17})


if __name__ == "__main__":
    unittest.main()

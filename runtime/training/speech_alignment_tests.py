"""Compare header-based CTC eligibility with the real frontend and subsampler."""
import json
from pathlib import Path
import tempfile
from types import SimpleNamespace
import unittest

import numpy as np
import soundfile as sf
import torch
from torch import nn
from transformers import Gemma4AudioFeatureExtractor
from transformers.models.gemma4.modeling_gemma4 import Gemma4AudioSubSampleConvProjectionLayer

from audio_ctc import SpeechDataset, load_manifest, read_audio
from speech_alignment import filter_training_alignment, raw_frame_counter


class SpeechAlignmentTests(unittest.TestCase):
    def setUp(self):
        torch.set_num_threads(1)
        self.extractor = Gemma4AudioFeatureExtractor()
        self.encoder = nn.Sequential(Gemma4AudioSubSampleConvProjectionLayer(1, 2, 1e-6),
                                     Gemma4AudioSubSampleConvProjectionLayer(2, 2, 1e-6))

    def test_header_counts_match_frontend_masks_after_resampling_and_subsampling(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            source = []
            # Cover half-window, hop and subsampling boundaries in mixed batches.
            for rate in [8000, 16000, 22050, 44100, 48000]:
                for samples in [159, 160, 161, 319, 320, 321, 799, 800, 801, 1921]:
                    name = f"{rate}-{samples}.wav"
                    sf.write(root / name, np.zeros(samples), rate, subtype="PCM_16")
                    source.append({"audio_path": name, "text": "sample", "language": "en"})
            manifest = root / "train.jsonl"
            manifest.write_text("\n".join(json.dumps(row) for row in source) + "\n")
            rows = load_manifest(manifest)
            audio = [read_audio(row["audio_path"]) for row in rows]
            features = self.extractor(audio, sampling_rate=16000, padding=True,
                                      max_length=None, truncation=False, return_tensors="pt")
            hidden = features["input_features"].unsqueeze(1)
            mask = features["input_features_mask"]
            for layer in self.encoder:
                hidden, mask = layer(hidden, mask)
            count = raw_frame_counter(self.extractor, self.encoder)
            self.assertEqual([count(row) for row in rows], mask.sum(-1).tolist())

    def test_raw_and_cached_training_retain_the_same_rows_without_changing_source_records(self):
        count = raw_frame_counter(self.extractor, self.encoder)
        rows = [{"sha256": str(index), "text": "repeated", "sample_rate": 16000,
                 "audio_frames": samples, "dataset_source_name": "speech", "language": "en"}
                for index, samples in enumerate([1600, 160, 3200])]
        vocabulary = SimpleNamespace(encode=lambda _: [1, 1])
        raw = SpeechDataset(rows, vocabulary)
        cached = SimpleNamespace(rows=rows, vocabulary=vocabulary)
        entries = {row["sha256"]: count(row) for row in rows}
        raw_report = filter_training_alignment(raw, count)
        cached_report = filter_training_alignment(cached, lambda row: entries[row["sha256"]])
        self.assertEqual(raw_report, cached_report)
        self.assertEqual([row["sha256"] for row in raw.rows], ["0", "2"])
        self.assertEqual(len(rows), 3)
        self.assertEqual(raw_report["excluded_records"][0]["minimum_frames"], 3)

    def test_input_check_can_stop_before_training(self):
        progress = SimpleNamespace(should_stop=lambda: True)
        dataset = SimpleNamespace(rows=[{"text": "sample"}])
        with self.assertRaisesRegex(InterruptedError, "input check stopped"):
            filter_training_alignment(dataset, lambda _: 1, progress)


if __name__ == "__main__":
    unittest.main()

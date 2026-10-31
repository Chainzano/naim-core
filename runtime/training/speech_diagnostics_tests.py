"""Check scoring and training changes with synthetic tensors; no model download."""
import unittest
import torch
from asr_server import frame_predictions
from speech_audit import choose_rows
from speech_calibration import eligible, select_calibration, summarize
from speech_diagnostics import hard_wer, mask_features, validate_options
from speech_hub import bounded_training_ids, mono_audio, prepare_hub
from speech_sampling import mixture_weights

class DiagnosticTests(unittest.TestCase):
    def test_raw_audio_augmentation_keeps_recording_ids_and_encoder_gradients(self):
        import hashlib
        from pathlib import Path
        from types import SimpleNamespace
        import tempfile
        import numpy as np
        import soundfile as sf
        from audio_ctc import CTCReader, SpeechDataset, collator
        from speech_cache import cached_collator
        from speech_diagnostics import sample_id

        class Encoder(torch.nn.Module):
            def __init__(self):
                super().__init__()
                self.config = SimpleNamespace(hidden_size=4, output_proj_dims=4)
                self.projection = torch.nn.Linear(4, 4)

            def forward(self, input_features, attention_mask, return_dict):
                return SimpleNamespace(last_hidden_state=self.projection(input_features), attention_mask=attention_mask)

        def extractor(audio, **kwargs):
            return {"input_features": torch.ones(len(audio), 20, 4),
                    "input_features_mask": torch.ones(len(audio), 20, dtype=torch.bool)}

        with tempfile.TemporaryDirectory() as temp:
            audio = Path(temp) / "clip.wav"
            sf.write(audio, np.full(1600, .125, dtype=np.float32), 16000)
            row = {"audio_path": str(audio), "text": "words", "sha256": hashlib.sha256(audio.read_bytes()).hexdigest()}
            vocabulary = SimpleNamespace(decoder="subword", size=3, encode=lambda text: [1])
            data = SpeechDataset([row], vocabulary)
            batch = collator(extractor)([data[0]])
            cached = cached_collator([{"cached_features": torch.ones(20, 4), "labels": [1], "sample_id": sample_id(row)}])
            self.assertTrue(torch.equal(batch["augmentation_ids"], cached["augmentation_ids"]))
            encoder = Encoder()
            model = CTCReader(encoder, vocabulary, {"method": "ctc_lora", "reader_layers": 0, "reader_hidden_size": 4,
                "feature_time_mask_probability": 1, "feature_time_mask_fraction": .2,
                "feature_time_mask_count": 1, "feature_time_mask_max_frames": 8, "seed": 42})
            loss = model(**batch)["loss"]
            loss.backward()
            self.assertTrue(torch.isfinite(loss))
            self.assertTrue(torch.isfinite(encoder.projection.weight.grad).all())
            self.assertGreater(encoder.projection.weight.grad.abs().sum().item(), 0)

    def test_source_stop_precedes_network_access(self):
        from unittest.mock import patch
        class Stopped:
            def should_stop(self): return True
        with patch("speech_hub.HfApi", side_effect=AssertionError("network access after stop")):
            with self.assertRaisesRegex(InterruptedError, "preparation stopped"):
                prepare_hub({}, Stopped())

    def test_pinned_rows_without_speaker_or_recording_columns(self):
        import io
        import json
        import tempfile
        from pathlib import Path
        from types import SimpleNamespace
        from unittest.mock import patch, Mock
        import numpy as np
        import pyarrow as pa
        import pyarrow.parquet as pq
        import soundfile as sf
        from progress import Progress
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "source"; source.mkdir()
            output = Path(directory) / "output"; output.mkdir()
            (source / "README.md").write_text("Synthetic source")
            files = []
            for number, split in enumerate(["train", "validation", "test"]):
                stream = io.BytesIO()
                sf.write(stream, np.full(100, (number + 1) / 10, dtype=np.float32), 16000, format="WAV", subtype="FLOAT")
                rows = [{"audio":{"bytes":stream.getvalue(), "path":split + ".wav"}, "text":split}]
                if split == "train": rows.append({**rows[0], "text":"validation"})
                filename = split + ".parquet"; files.append(filename)
                pq.write_table(pa.Table.from_pylist(rows), source / filename)
            job = {"job_id":"source", "node_name":"storage", "output_root":str(output), "training_config":{"dataset_recipe":{
                "repo_id":"synthetic/source", "revision":"a" * 40, "name":"synthetic", "version":"v1", "language":"ru", "license":"fixture",
                "speaker_namespace":"synthetic", "columns":{"audio":"audio", "text":"text", "id":"", "speaker":""},
                "partitions":[{"prefix":split, "split":split, "subset":split} for split in ["train", "validation", "test"]]}}}
            api = Mock(); api.dataset_info.return_value = SimpleNamespace(sha="a" * 40, siblings=[SimpleNamespace(rfilename=f) for f in files])
            fs = Mock(); fs.open.side_effect = lambda path, *args, **kwargs: (source / Path(path).name).open("rb")
            with patch("speech_hub.HfApi", return_value=api), patch("speech_hub.HfFileSystem", return_value=fs), patch("speech_hub.hf_hub_download", side_effect=lambda repo, filename, **kwargs:str(source / filename)):
                prepare_hub(job, Progress(job))
            rows = [json.loads(line) for line in (output / "train.jsonl").read_text().splitlines()]
            self.assertEqual(len(rows), 1)
            self.assertEqual(rows[0]["source_id"], "train.parquet:0")
            self.assertIsNone(rows[0]["speaker_id"])
            quality = json.loads((output / "quality.json").read_text())
            self.assertFalse(quality["speaker_overlap_checked"])
            self.assertEqual(quality["training_exclusions"], {"held_out_text":1})

    def test_duplicate_channels_keep_exact_samples(self):
        import numpy as np
        mono = np.array([[0], [.125], [-.25], [.5]], dtype=np.float32)
        for channels in [1, 2, 4]:
            source = np.repeat(mono, channels, axis=1)
            actual = mono_audio(source, 16000, "clip")
            np.testing.assert_array_equal(actual, mono)
            np.testing.assert_array_equal(source, np.repeat(mono, channels, axis=1))
        with self.assertRaisesRegex(ValueError, "explicit channel policy"):
            mono_audio(np.concatenate([mono, -mono], axis=1), 16000, "clip")
        with self.assertRaisesRegex(ValueError, "unsupported audio format"):
            mono_audio(mono, 0, "clip")

    def test_source_resampling_uses_the_original_rate_without_mixing(self):
        import numpy as np
        from scipy.signal import resample_poly
        mono = np.sin(np.arange(3200, dtype=np.float32) / 17)[:, None]
        np.testing.assert_array_equal(mono_audio(np.repeat(mono, 2, axis=1), 32000, "clip"),
                                      resample_poly(mono, 1, 2, axis=0).astype(np.float32))
        self.assertEqual(len(mono_audio(mono, 8000, "clip")), 6400)
        with self.assertRaisesRegex(ValueError, "explicit channel policy"):
            mono_audio(np.concatenate([mono, -mono], axis=1), 32000, "clip")

    def test_repeated_source_ids_preserve_every_recording_across_shards(self):
        import hashlib
        import io
        import json
        import tempfile
        from pathlib import Path
        from types import SimpleNamespace
        from unittest.mock import patch, Mock
        import numpy as np
        import pyarrow as pa
        import pyarrow.parquet as pq
        import soundfile as sf
        from audio_ctc import load_manifest
        from progress import Progress
        from speech_dataset import digest
        from speech_mixture import verify_source
        with tempfile.TemporaryDirectory() as directory:
            source = Path(directory) / "source"; source.mkdir()
            output = Path(directory) / "output"; output.mkdir()
            (source / "README.md").write_text("Synthetic source with shared prompt IDs")
            files, expected = [], {}
            for number, split in enumerate(["train", "validation", "test"]):
                for shard in range(2):
                    rows = []
                    filename = f"{split}-{shard}.parquet"; files.append(filename)
                    for index in range(2):
                        pcm = np.full(100, (number * 4 + shard * 2 + index + 1) / 20, dtype=np.float32)
                        stream = io.BytesIO()
                        sf.write(stream, pcm, 16000, format="WAV", subtype="FLOAT")
                        rows.append({"id": split, "audio": {"bytes": stream.getvalue(), "path": "clip.wav"},
                                     "text": f"{split} shard {shard} recording {index}"})
                        expected[f"{filename}:{index}"] = pcm
                    if split == "train" and shard == 0:
                        rows.append({**rows[0], "id": "validation", "text": "exclude shared held out source ID"})
                    pq.write_table(pa.Table.from_pylist(rows), source / filename)
            job = {"job_id": "recordings", "node_name": "storage", "output_root": str(output), "training_config": {"dataset_recipe": {
                "repo_id": "synthetic/source", "revision": "a" * 40, "name": "synthetic", "version": "v2", "language": "ru", "license": "fixture",
                "speaker_namespace": "synthetic", "columns": {"audio": "audio", "text": "text", "id": "id", "speaker": ""},
                "partitions": [{"prefix": split, "split": split, "subset": split} for split in ["train", "validation", "test"]]}}}
            api = Mock(); api.dataset_info.return_value = SimpleNamespace(sha="a" * 40, siblings=[SimpleNamespace(rfilename=f) for f in files])
            fs = Mock(); fs.open.side_effect = lambda path, *args, **kwargs: (source / Path(path).name).open("rb")
            with patch("speech_hub.HfApi", return_value=api), patch("speech_hub.HfFileSystem", return_value=fs), patch("speech_hub.hf_hub_download", side_effect=lambda repo, filename, **kwargs: str(source / filename)):
                prepare_hub(job, Progress(job))
            for split in ["train", "validation", "test"]:
                rows = load_manifest(output / (split + ".jsonl"))
                self.assertEqual(len(rows), 4)
                self.assertEqual({row["source_id"] for row in rows}, {split})
                self.assertEqual(len({row["recording_id"] for row in rows}), 4)
                for row in rows:
                    actual, rate = sf.read(row["audio_path"], dtype="float32", always_2d=True)
                    self.assertEqual(rate, 16000)
                    np.testing.assert_array_equal(actual[:, 0], expected[row["recording_id"]])
                    self.assertEqual(row["pcm_sha256"], hashlib.sha256(actual.tobytes()).hexdigest())
                    self.assertEqual(row["sha256"], digest(row["audio_path"]))
            quality = json.loads((output / "quality.json").read_text())
            self.assertEqual(quality["recording_id_policy"], "pinned_file_row")
            self.assertEqual(quality["source_id_policy"], "source_column")
            self.assertEqual(quality["training_exclusions"], {"held_out_source_id": 1})
            verify_source({"name": "synthetic", "dataset_root": str(output), "dataset_artifact": {
                "version": "v2", "manifest_sha256": digest(output / "dataset-version.json")}})

    def test_masking_repeatability_and_padding(self):
        features = torch.ones(4, 100, 3)
        mask = torch.arange(100).expand(4, -1) < torch.tensor([60, 70, 80, 90])[:, None]
        ids = torch.tensor([1, 2, 3, 4])
        config = {"feature_time_mask_probability": 1, "feature_time_mask_count": 2, "feature_time_mask_max_frames": 8, "feature_time_mask_fraction": .05, "seed": 42}
        value = mask_features(features, mask, config, ids, 10)
        self.assertTrue(torch.equal(value, mask_features(features, mask, config, ids, 10)))
        self.assertFalse(torch.equal(value, mask_features(features, mask, config, ids, 11)))
        self.assertTrue(torch.equal(value[~mask], features[~mask]))
        self.assertTrue(torch.equal(features, torch.ones_like(features)))
        self.assertTrue(((value == 0).any(-1).sum(-1) <= torch.tensor([6, 6, 8, 8])).all())
        self.assertIs(mask_features(features, mask, {}, None, 0), features)

    def test_invalid_values_and_missing_subsets(self):
        for config in [{"selection_subsets": [[]]}, {"feature_time_mask_probability": True}, {"feature_time_mask_fraction": float("nan")}, {"feature_time_mask_count": 1.2}]:
            with self.assertRaises(ValueError): validate_options(config)
        with self.assertRaises(ValueError): hard_wer({"a_wer": .2}, ["a", "b"])
        self.assertAlmostEqual(hard_wer({"a_wer": .2, "b_wer": .4}, ["a", "b"]), .3)

    def test_bias_zero_and_compact_scores(self):
        logits = torch.tensor([[1., 1., .5], [0., 2., 2.], [2., 1., .2]])
        original = logits.clone()
        blank = logits[:, 0]; spoken, token = logits[:, 1:].max(-1); token += 1
        for dtype in [torch.float32, torch.bfloat16]:
            source = logits.to(dtype)
            for bias in [-2, -1, -.5, 0, .5, 1]:
                ids, _ = frame_predictions(source, bias)
                expected = source.float().clone(); expected[:, 0] += bias
                self.assertTrue(torch.equal(ids, expected.argmax(-1)))
                self.assertTrue(torch.equal(ids, torch.where(blank + bias >= spoken, 0, token)))
        rounded = torch.tensor([[16, 17, 16]], dtype=torch.bfloat16)
        self.assertEqual(frame_predictions(rounded, .99)[0].item(), 1)
        self.assertTrue(torch.equal(logits, original))

    def test_biased_confidence_matches_full_fp32_without_mutation(self):
        torch.manual_seed(42)
        for dtype in [torch.float32, torch.bfloat16]:
            for rows in [0, 1, 17]:
                source = torch.randn(rows, 32).to(dtype)
                original = source.clone()
                for bias in [-2, -.5, .99, 1]:
                    expected = source.float().clone()
                    expected[:, 0] += bias
                    ids = expected.argmax(-1)
                    spoken = ids != 0
                    confidence = expected[spoken].softmax(-1).gather(-1, ids[spoken, None]).squeeze(-1)
                    actual_ids, actual_confidence = frame_predictions(source, bias)
                    self.assertTrue(torch.equal(actual_ids, ids))
                    torch.testing.assert_close(actual_confidence, confidence)
                    self.assertTrue(torch.equal(source, original))

    def test_zero_weight_only_excludes_training(self):
        rows = [{"dataset_source_name": name} for name in ["libri", "ami", "ami"]]
        sources = [{"name": name, "sampling_weight": .5} for name in ["libri", "ami"]]
        self.assertEqual(mixture_weights(rows, sources, {"libri": 1, "ami": 0}), [1, 0, 0])
        for override in [{"libri": 1}, {"libri": 0, "ami": 0}, {"libri": True, "ami": 1}, {"libri": "1", "ami": 1}]:
            with self.assertRaises(ValueError): mixture_weights(rows, sources, override)

    def test_shared_score_and_retention(self):
        summary = summarize([{"subset": "a", "reference": "one two", "hypothesis": "one"}, {"subset": "b", "reference": "three", "hypothesis": "three"}], ["a", "b"])
        self.assertEqual(summary["hard_wer"], .25)
        self.assertEqual(summary["subsets"]["a"]["deletions"], 1)
        self.assertFalse(eligible(summary, {"retention_limits": {"a": .4}}))
        self.assertFalse(eligible(summary, {"baseline_evaluation": {"subsets": {"a": {"wer": .4}}}, "retention_subsets": ["a"]}))
        values = [{"bias": -1, "evaluation": {"hard_wer": .1}, "eligible": False}, {"bias": 0, "evaluation": {"hard_wer": .2}, "eligible": True}, {"bias": .5, "evaluation": {"hard_wer": .2}, "eligible": True}]
        self.assertEqual(select_calibration(values)["bias"], 0)

    def test_sampling_bound_and_source_balance(self):
        candidates = [("a", str(i), 7) for i in range(20)]
        selected = bounded_training_ids(candidates, 35 / 3600, 42)
        self.assertEqual(selected, bounded_training_ids(list(reversed(candidates)), 35 / 3600, 42))
        self.assertEqual(len(selected), 5)
        rows = [{"dataset_source_name": name, "audio_path": name + str(i), "duration_seconds": duration} for name in ["fleurs", "vox", "ami"] for i, duration in enumerate([3] * 60 + [10] * 60)]
        audit = choose_rows(rows)
        self.assertEqual(len(audit), 300)
        self.assertEqual(audit, choose_rows(list(reversed(rows))))
        self.assertEqual(sum(row["duration_seconds"] < 8 for row in audit), 150)

if __name__ == "__main__": unittest.main()

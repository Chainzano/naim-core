"""Small data checks; no model download, training or inference."""
import json
import tempfile
import tarfile
import unittest
from unittest.mock import patch, Mock
from pathlib import Path
from types import SimpleNamespace

from progress import Progress, atomic_json
from speech_dataset import digest
from speech_mixture import prepare_mixture, protect_training, verify_source


class SplitTests(unittest.TestCase):
    def test_cross_source_text_and_pcm_and_shared_speaker_namespace(self):
        held = [{"source": "vox", "source_id": "held", "text": "Read this", "speaker_id": "vox:1", "pcm_sha256": "pcm"}]
        train = [
            {"source": "other", "source_id": "a", "text": "READ THIS!", "speaker_id": "other:1"},
            {"source": "vox", "source_id": "b", "text": "different", "speaker_id": "vox:1"},
            {"source": "other", "source_id": "c", "text": "another", "pcm_sha256": "pcm"},
            {"source": "vox", "source_id": "held", "text": "same source id"},
            {"source": "other", "source_id": "held", "text": "keep unknown speaker"}]
        kept, rejected = protect_training(train, held)
        self.assertEqual(kept, [train[-1]])
        self.assertEqual(rejected, {"text": 1, "speaker_id": 1, "pcm_sha256": 1, "source_id": 1})
        self.assertEqual(held[0]["text"], "Read this")

    def test_invalid_mixture_settings_fail_before_source_reads(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            sources = [{"name": "", "sampling_weight": 1, "vocabulary": True}, {"name": "b", "sampling_weight": 1}]
            job = {"job_id": "invalid", "output_root": str(root), "training_config": {"dataset_recipe": {"sources": sources}}}
            with self.assertRaisesRegex(ValueError, "distinct"):
                prepare_mixture(job, Progress(job))
            sources[0]["name"] = "a"; sources[0]["sampling_weight"] = float("nan")
            with self.assertRaisesRegex(ValueError, "positive"):
                prepare_mixture(job, Progress(job))
            sources[0]["sampling_weight"] = 1; sources[0]["vocabulary"] = False
            with self.assertRaisesRegex(ValueError, "dictionary"):
                prepare_mixture(job, Progress(job))

    def test_source_version_detects_changed_data(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "data").write_text("a")
            atomic_json(root / "dataset-version.json", {"version": "v1", "quality": {"valid": True}, "files": [
                {"path": "data", "sha256": digest(root / "data"), "size_bytes": 1}]})
            source = {"name": "source", "dataset_root": str(root), "dataset_artifact": {
                "version": "v1", "manifest_sha256": digest(root / "dataset-version.json")}}
            verify_source(source)
            (root / "data").write_text("b")
            with self.assertRaisesRegex(ValueError, "checksum"):
                verify_source(source)

    def test_mixture_archive_excludes_audio_and_mutable_runtime_files(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            sources = []
            for name in ["alpha", "beta"]:
                source = root / name; source.mkdir()
                atomic_json(source / "words.json", ["<unk>", "alpha", "beta", "train", "validation", "test"])
                for split in ["train", "validation", "test"]:
                    (source / (split + ".wav")).write_bytes(b"audio")
                    row = {"source": name, "source_id": name + split, "text": name + " " + split,
                           "speaker_id": name + split, "pcm_sha256": name + split, "language": "en",
                           "audio_path": split + ".wav", "duration_seconds": 1}
                    (source / (split + ".jsonl")).write_text(json.dumps(row) + "\n")
                files = [{"path": path.name, "size_bytes": path.stat().st_size, "sha256": digest(path)} for path in source.iterdir()]
                atomic_json(source / "dataset-version.json", {"version": name, "quality": {"valid": True}, "files": files})
                sources.append({"name": name, "dataset_root": str(source), "sampling_weight": 1, "vocabulary": name == "alpha",
                    "dataset_artifact": {"version": name, "manifest_sha256": digest(source / "dataset-version.json")}})
            output = root / "mixture"; output.mkdir()
            (output / "training-job-9.json").write_text("runtime metadata")
            (output / "logs.jsonl").write_text("runtime logs")
            job = {"job_id": "mixture", "node_name": "storage", "output_root": str(output),
                   "training_config": {"dataset_recipe": {"version": "mix", "sources": sources}}}
            prepare_mixture(job, Progress(job))
            manifest = json.loads((output / "dataset-version.json").read_text())
            with tarfile.open(output / "package/dataset.tar") as archive:
                self.assertEqual(set(archive.getnames()), {"dataset-version.json", "train.jsonl", "validation.jsonl", "test.jsonl",
                    "words.json", "quality.json", "sources.json"})
                for item in manifest["files"]:
                    import hashlib
                    self.assertEqual(hashlib.sha256(archive.extractfile(item["path"]).read()).hexdigest(), item["sha256"])
            self.assertEqual(len(manifest["sources"]), 2)
            self.assertFalse((output / "audio").exists())
            # Only retained training words may extend the fixed dictionary.
            training = Path(sources[1]["dataset_root"]) / "train.jsonl"
            row = json.loads(training.read_text()); row["text"] = "новый чай"
            training.write_text(json.dumps(row) + "\n")
            marker = training.parent / "dataset-version.json"
            saved = json.loads(marker.read_text())
            for entry in saved["files"]:
                if entry["path"] == "train.jsonl":
                    entry.update(size_bytes=training.stat().st_size, sha256=digest(training))
            atomic_json(marker, saved)
            sources[1]["dataset_artifact"]["manifest_sha256"] = digest(marker)
            extended = root / "extended"; extended.mkdir()
            job.update(output_root=str(extended))
            job["training_config"]["dataset_recipe"]["vocabulary_policy"] = "extend"
            prepare_mixture(job, Progress(job))
            self.assertEqual(json.loads((extended / "words.json").read_text()),
                             ["<unk>", "alpha", "beta", "train", "validation", "test", "новый", "чай"])
            self.assertNotIn("beta validation", json.loads((extended / "words.json").read_text()))

    def test_source_rejects_reused_audio_paths_and_overwritten_row_checksums(self):
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "clip.wav").write_bytes(b"last recording")
            checksum = digest(root / "clip.wav")
            row = {"audio_path": "clip.wav", "sha256": checksum}
            auxiliary = root / "punctuation.jsonl"
            auxiliary.write_text(json.dumps({"text": "Punctuation training text."}))
            for first, error in [(row, "duplicate audio reference"), ({**row, "sha256": "0" * 64}, "audio row checksum")]:
                with self.subTest(error=error):
                    write = root / "train.jsonl"
                    write.write_text("\n".join(json.dumps(value) for value in [first, row]))
                    files = [{"path": p.name, "sha256": digest(p), "size_bytes": p.stat().st_size} for p in [write, root / "clip.wav", auxiliary]]
                    marker = root / "dataset-version.json"
                    atomic_json(marker, {"format": "naim-speech-dataset-v1", "version": "bad", "quality": {"valid": True}, "files": files})
                    with self.assertRaisesRegex(ValueError, error):
                        verify_source({"name": "source", "dataset_root": str(root), "dataset_artifact": {
                            "version": "bad", "manifest_sha256": digest(marker)}})
            write.write_text(json.dumps(row))
            files[0].update(sha256=digest(write), size_bytes=write.stat().st_size)
            atomic_json(marker, {"format": "naim-speech-dataset-v1", "version": "good", "quality": {"valid": True}, "files": files})
            verify_source({"name": "source", "dataset_root": str(root), "dataset_artifact": {
                "version": "good", "manifest_sha256": digest(marker)}})


class SamplingTests(unittest.TestCase):
    def test_feature_source_selection_does_not_open_unselected_recordings(self):
        import numpy as np
        import soundfile as sf
        from audio_ctc import load_manifest
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            for number in [1, 2]:
                sf.write(root / f"{number}.wav", np.full(160, number / 10, dtype=np.float32), 16000, subtype="FLOAT")
            rows = [{"audio_path": "unavailable.wav", "text": "existing cached audio", "language": "en", "dataset_source_name": "retained"}]
            rows.extend({"audio_path": f"{number}.wav", "text": "new audio", "language": "ru", "dataset_source_name": "new"} for number in [1, 2])
            manifest = root / "train.jsonl"
            manifest.write_text("\n".join(json.dumps(row) for row in rows))
            original = manifest.read_bytes()
            sources = [{"name": name, "dataset_root": str(root)} for name in ["retained", "new"]]
            with patch("soundfile.info", wraps=sf.info) as reads:
                selected = load_manifest(manifest, dataset_sources=sources, source_names={"new"})
            self.assertEqual(reads.call_count, 2)
            self.assertEqual(len(selected), 2)
            self.assertEqual({row["dataset_source_name"] for row in selected}, {"new"})
            self.assertEqual(manifest.read_bytes(), original)

    def test_weighted_distributed_stream_and_resume(self):
        import torch
        from accelerate.data_loader import BatchSamplerShard
        from torch.utils.data import BatchSampler
        from speech_sampling import EpochWeightedSampler, eligible, mixture_weights
        rows = [{"dataset_source_name": name} for name, count in [("a", 100), ("b", 500), ("c", 200)] for _ in range(count)]
        sources = [{"name": name, "sampling_weight": weight} for name, weight in [("a", .5), ("b", .45), ("c", .05)]]
        weights = mixture_weights(rows, sources)
        totals = {name: sum(weight for row, weight in zip(rows, weights) if row["dataset_source_name"] == name) for name in ["a", "b", "c"]}
        for source in sources:
            self.assertAlmostEqual(totals[source["name"]], source["sampling_weight"])
        sampler = EpochWeightedSampler(weights, 42)
        sampler.set_epoch(3)
        stream = list(sampler)
        self.assertEqual(stream, list(sampler))
        sampler.set_epoch(4)
        self.assertNotEqual(stream, list(sampler))
        def batches(rank):
            selected = EpochWeightedSampler(weights, 42)
            selected.set_epoch(3)
            return list(BatchSamplerShard(BatchSampler(selected, 2, drop_last=True), num_processes=2, process_index=rank))
        left, right = batches(0), batches(1)
        self.assertEqual([value for pair in zip(left, right) for batch in pair for value in batch], stream)
        # Resume reconstructs the epoch stream, then skips already consumed batches.
        for rank in [0, 1]:
            self.assertEqual(batches(rank)[17:], [left, right][rank][17:])
        self.assertTrue(eligible({"eval_clean": .05}, {"eval_clean": .05}))
        self.assertFalse(eligible({"eval_clean": .051}, {"eval_clean": .05}))
        self.assertFalse(eligible({}, {"eval_clean": .05}))

    def test_empty_official_audio_remains_in_scoring(self):
        import numpy as np
        import soundfile as sf
        from benchmark_asr import measure
        from audio_ctc import load_manifest
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            sf.write(root / "empty.wav", np.zeros(0, dtype=np.float32), 16000, subtype="FLOAT")
            sf.write(root / "speech.wav", np.ones(1600, dtype=np.float32) * .1, 16000, subtype="FLOAT")
            rows = [{"audio_path": name, "text": "hello", "language": "en"} for name in ["empty.wav", "speech.wav"]]
            (root / "test.jsonl").write_text("\n".join(json.dumps(row) for row in rows))
            with self.assertRaisesRegex(ValueError, "empty"):
                load_manifest(root / "test.jsonl")
            loaded = load_manifest(root / "test.jsonl", allow_empty_audio=True)
            calls = []
            def transcribe(audio, language):
                calls.append(len(audio))
                return {"text": "hello" if np.any(audio) else ""}
            progress = Mock()
            progress.should_stop.return_value = False
            result = measure(loaded, transcribe, progress)
            progress.emit.assert_called_with("metrics", phase="evaluating", rows_done=2,
                                             total_rows=2, audio_seconds=.1)
            self.assertTrue(result["complete"])
            self.assertEqual(result["invalid_source_audio"], 1)
            self.assertEqual(result["languages"]["en"]["clips"], 2)
            self.assertEqual(result["languages"]["en"]["wer"], .5)
            self.assertEqual(calls, [1600, 32000])

    def test_managed_evaluation_resolves_storage_source_roots(self):
        import numpy as np
        import soundfile as sf
        from benchmark_asr import run_job
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            source = root / "source"
            source.mkdir()
            sf.write(source / "speech.wav", np.ones(1600, dtype=np.float32) * .1, 16000, subtype="FLOAT")
            manifest = root / "test.jsonl"
            manifest.write_text(json.dumps({"audio_path": "speech.wav", "text": "hello", "language": "en", "dataset_source_name": "external"}) + "\n")
            job = {"base_model_path": str(root), "output_root": str(root), "dataset_source": str(manifest),
                   "training_config": {"dataset_root": str(root), "dataset_sources": [{"name": "external", "dataset_root": str(source)}]}}
            progress = Mock()
            progress.should_stop.return_value = False
            # This is a transport and report test. No real model runs on CPU.
            with (patch("asr_server.SpeechEngine") as engine,
                  patch("torch.cuda.synchronize"), patch("torch.cuda.current_device", return_value=0),
                  patch("torch.cuda.get_device_properties", return_value=SimpleNamespace(name="CUDA transport fixture", total_memory=8589934592)),
                  patch("torch.cuda.reset_peak_memory_stats"), patch("torch.cuda.max_memory_allocated", return_value=0),
                  patch("torch.cuda.max_memory_reserved", return_value=0)):
                engine.return_value.model = SimpleNamespace(
                    encoder=SimpleNamespace(is_loaded_in_4bit=False, is_loaded_in_8bit=False, hf_quantizer=None),
                    parameters=lambda: [SimpleNamespace(dtype="torch.bfloat16", numel=lambda: 123)])
                engine.return_value.transcribe.return_value = {"text": "hello"}
                run_job(job, progress)
                engine.assert_called_once_with(str(root), "cuda")
            report = progress.report.call_args.kwargs
            self.assertEqual(report["evaluation"]["languages"]["en"]["wer"], 0)
            self.assertEqual(report["evaluation"]["languages"]["en"]["clips"], 1)
            self.assertEqual(report["hardware"]["gpu_name"], "CUDA transport fixture")
            self.assertEqual(report["hardware"]["gpu_total_memory_bytes"], 8589934592)
            self.assertEqual(report["precision"], {"bfloat16": 123})
            self.assertEqual(report["quantization"], "none")
            self.assertGreater(report["process_peak_rss_bytes"], 0)
            self.assertGreaterEqual(report["load_and_warmup_seconds"], 0)
            self.assertTrue(report["load_verified"])

    def test_multiple_caches_require_same_encoder_and_relabel_with_current_dictionary(self):
        import torch
        from safetensors.torch import save_file
        from speech_cache import CachedSpeechDataset
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            atomic_json(root / "words.json", ["<unk>", "hello"])
            vocab = SimpleNamespace(root=root, decoder="word_embeddings", encode=lambda _: [2])
            caches = []
            for index in range(2):
                cache = root / str(index); cache.mkdir(); caches.append(str(cache))
                (cache / "vocabulary").mkdir()
                atomic_json(cache / "vocabulary/preprocessor_config.json", {"sampling_rate": 16000})
                save_file({"features": torch.ones(3, 8, dtype=torch.bfloat16)}, str(cache / "shard.safetensors"))
                atomic_json(cache / "index-rank-0.json", [{"id": str(index), "shard": "shard.safetensors", "offset": 0, "frames": 3}])
                atomic_json(cache / "feature-cache.json", {"complete": True, "encoder_sha256": "same", "base_config_sha256": "config",
                    "audio_feature_layer": "last", "vocabulary_sha256": digest(root / "words.json"),
                    "files": [{"path": name, "sha256": digest(cache / name)} for name in ["shard.safetensors", "index-rank-0.json"]]})
            dataset = CachedSpeechDataset(caches, [{"sha256": str(index), "text": "hello"} for index in range(2)], vocab)
            self.assertEqual(len(dataset), 2)
            self.assertEqual(dataset[1]["cached_features"].shape, (3, 8))
            atomic_json(root / "words.json", ["<unk>", "hello", "чай"])
            vocab.encode = lambda _: [3]
            extended = CachedSpeechDataset(caches, [{"sha256": "1", "text": "чай"}], vocab)
            self.assertEqual(extended[0]["labels"], [3])
            self.assertTrue(torch.equal(extended[0]["cached_features"], dataset[1]["cached_features"]))
            report = Path(caches[1]) / "feature-cache.json"
            value = json.loads(report.read_text()); value["encoder_sha256"] = "changed"; atomic_json(report, value)
            with self.assertRaisesRegex(ValueError, "incompatible"):
                CachedSpeechDataset(caches, [], vocab)


if __name__ == "__main__":
    unittest.main()

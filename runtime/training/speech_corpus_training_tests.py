"""Exercise protected training preparation on real archive and audio files."""
import csv
import io
import json
from pathlib import Path
import tarfile
import unittest

from executor_sdk import artifact
from executors.speech_corpus_training import prepare, speaker_order
from executors.speech_inputs import augment
import speech_input_workflow_tests as fixtures


class CorpusTrainingTests(unittest.TestCase):
    setUp = fixtures.InputWorkflowTests.setUp
    corpus = fixtures.InputWorkflowTests.corpus

    def training_request(self):
        import numpy as np
        import soundfile as sf
        value = self.corpus()
        root = Path(value["inputs"]["source"]["path"])
        for language in ["en", "ru"]:
            metadata = root / "transcript" / language / "train.tsv"
            with metadata.open("w", newline="") as stream:
                writer = csv.DictWriter(stream, delimiter="\t", fieldnames=["client_id", "sentence", "path"])
                writer.writeheader()
                for index in range(6):
                    speaker = language + "-test" if index == 0 else language + "-speaker-" + str(index % 2)
                    writer.writerow({"client_id": speaker, "sentence": language + " training sentence " + str(index),
                                     "path": language + "-train-" + str(index) + ".wav"})
            shard = root / "audio" / language / "train" / "part.tar"
            shard.parent.mkdir(parents=True)
            with tarfile.open(shard, "w") as archive:
                for index in range(5):
                    stream = io.BytesIO()
                    sf.write(stream, np.sin(np.arange(3200) * 2 * np.pi * (1000 + 50 * index + (language == "ru") * 300) / 16000) * .1,
                             16000, format="WAV")
                    payload = stream.getvalue()
                    member = tarfile.TarInfo("clips/" + language + "-train-" + str(index) + ".wav")
                    member.size = len(payload)
                    archive.addfile(member, io.BytesIO(payload))
        protected = self.root / "protected"
        protected.mkdir()
        row = {"source": "other", "source_id": "protected", "text": "protected text", "pcm_sha256": "protected-pcm"}
        (protected / "test.jsonl").write_text(json.dumps(row) + "\n")
        value["parameters"].update(max_train_hours=1, max_recordings_per_speaker=2, sample_seed=42)
        value.update(job_id="training-source", assignment_id=1)
        value["inputs"] = {"source": artifact("dataset", root, provenance={"revision": "a" * 40}),
                           "checks": artifact("dataset", protected, splits={"test": 1})}
        return value

    def test_train_audio_excludes_official_speakers_and_reports_shard_scope(self):
        value = self.training_request()
        result = prepare(value)
        root = Path(result["path"])
        rows = [json.loads(line) for line in (root / "train.jsonl").read_text().splitlines()]
        self.assertEqual(len(rows), 8)
        self.assertEqual(result["splits"], {"train": 8, "validation": 0, "test": 0})
        self.assertFalse(any(row["speaker_id"].endswith("-test") for row in rows))
        self.assertTrue(all((root / row["audio_path"]).is_file() for row in rows))
        quality = result["inspection"]
        self.assertEqual(quality["exclusions"]["speaker_id"], 2)
        self.assertEqual(quality["exclusions"]["en:outside_connected_shards"], 1)
        self.assertEqual(quality["exclusions"]["ru:outside_connected_shards"], 1)
        self.assertEqual(json.loads((root / "words.json").read_text()), ["<unk>"])
        self.assertTrue((root / "licenses/source-README.md").is_file())

    def test_hour_limit_is_measured_and_sample_is_repeatable(self):
        value = self.training_request()
        value["parameters"]["max_train_hours"] = .45 / 3600
        first = prepare(value)
        other = self.root / "repeat"
        other.mkdir()
        second = prepare({**value, "output_root": str(other)})
        self.assertEqual((Path(first["path"]) / "train.jsonl").read_bytes(),
                         (Path(second["path"]) / "train.jsonl").read_bytes())
        self.assertTrue(all(info["hours"] <= .45 / 3600 for info in first["inspection"]["training"].values()))
        self.assertEqual(first["splits"]["train"], 4)

    def test_empty_normalized_transcripts_are_reported_before_sampling(self):
        from audio_ctc import load_manifest
        value = self.training_request()
        source = Path(value["inputs"]["source"]["path"])
        metadata = source / "transcript/ru/train.tsv"
        with metadata.open(newline="") as stream:
            reader = csv.DictReader(stream, delimiter="\t")
            fields, rows = reader.fieldnames, list(reader)
        rows[1]["sentence"] = "?????? ???? ?????, ??? ????????? ???? ??? ??????"
        with metadata.open("w", newline="") as stream:
            writer = csv.DictWriter(stream, delimiter="\t", fieldnames=fields)
            writer.writeheader()
            writer.writerows(rows)
        value["inputs"]["source"] = artifact(
            "dataset", source, provenance={"revision": "a" * 40})
        output = prepare(value)
        self.assertEqual(output["inspection"]["exclusions"]["ru:empty_transcript"], 1)
        self.assertEqual(output["splits"]["train"], 7)
        root = Path(output["path"])
        prepared = load_manifest(root / "train.jsonl")
        self.assertEqual(len(prepared), 7)
        self.assertTrue(all(row["text"] for row in prepared))

    def test_source_selection_balances_speakers_and_limits_each(self):
        rows = [{"speaker_id": speaker, "source_id": speaker + str(index)} for speaker in ["a", "b", "c"] for index in range(5)]
        ordered = list(speaker_order(rows, 42, 2))
        self.assertEqual(len(ordered), 6)
        self.assertEqual(len({row["speaker_id"] for row in ordered[:3]}), 3)
        self.assertEqual(ordered, list(speaker_order(list(reversed(rows)), 42, 2)))

    def test_protected_text_and_pcm_are_excluded_before_publication(self):
        import hashlib
        from executors.speech_corpus import recording_samples
        value = self.training_request()
        source = Path(value["inputs"]["source"]["path"])
        with tarfile.open(source / "audio/en/train/part.tar") as archive:
            with archive.extractfile("clips/en-train-2.wav") as stream:
                identity = hashlib.sha256(recording_samples(stream, "recording").tobytes()).hexdigest()
        protected = Path(value["inputs"]["checks"]["path"])
        rows = [{"source": "other", "source_id": "text", "text": "en training sentence 1"},
                {"source": "other", "source_id": "pcm", "text": "separate held out text", "pcm_sha256": identity}]
        (protected / "test.jsonl").write_text("".join(json.dumps(row) + "\n" for row in rows))
        value["inputs"]["checks"] = artifact("dataset", protected, splits={"test": len(rows)})
        output = prepare(value)
        quality = output["inspection"]
        self.assertEqual(quality["exclusions"]["text"], 1)
        self.assertEqual(quality["exclusions"]["en:held_out_pcm"], 1)
        prepared = [json.loads(line) for line in (Path(output["path"]) / "train.jsonl").read_text().splitlines()]
        self.assertFalse(any(row["pcm_sha256"] == identity or row["text"] == rows[0]["text"] for row in prepared))

    def test_unsafe_archive_members_are_rejected(self):
        value = self.training_request()
        source = Path(value["inputs"]["source"]["path"])
        with tarfile.open(source / "audio/en/train/part.tar", "a") as archive:
            member = tarfile.TarInfo("../escape.wav")
            member.size = 1
            archive.addfile(member, io.BytesIO(b"x"))
        value["inputs"]["source"] = artifact("dataset", source, provenance={"revision": "a" * 40})
        with self.assertRaisesRegex(ValueError, "relative and contained"):
            prepare(value)

    def test_empty_protection_and_invalid_budgets_are_rejected(self):
        value = self.training_request()
        for hours in [0, -1, True, float("inf")]:
            with self.subTest(hours=hours), self.assertRaises(ValueError):
                prepare({**value, "parameters": {**value["parameters"], "max_train_hours": hours}})
        (Path(value["inputs"]["checks"]["path"]) / "test.jsonl").write_text("")
        value["inputs"]["checks"] = artifact("dataset", Path(value["inputs"]["checks"]["path"]))
        with self.assertRaisesRegex(ValueError, "nonempty protected"):
            prepare(value)

    def test_additional_training_keeps_checks_vocabulary_and_source_bindings(self):
        def row(identity, text):
            return {"pcm_sha256": identity, "sha256": identity, "source": "fixture", "source_id": identity, "text": text}
        def dataset(name, rows):
            root = self.root / name
            root.mkdir()
            for split, values in rows.items():
                (root / (split + ".jsonl")).write_text("".join(json.dumps(row) + "\n" for row in values))
            (root / "words.json").write_text('["<unk>","original"]')
            (root / "dataset-version.json").write_text(json.dumps({"version": name}))
            return artifact("dataset", root, format="naim-speech-dataset-v1", source_name=name,
                            splits={key: len(values) for key, values in rows.items()})
        base = dataset("base", {"train": [row("original", "original")], "validation": [row("dev", "dev")],
                                "test": [row("test", "test")], "regression-test": [row("reg", "reg")]})
        extra = dataset("extra", {"train": [row("new", "new"), row("original", "original"), row("test", "test")]})
        value = {"job_id": "augmentation", "assignment_id": 1, "node_name": "store01", "output_root": str(self.output), "parameters": {"version": "expanded", "sampling_weights": {"extra": .2}},
                 "inputs": {"training": base, "additions": [extra]}}
        expanded = augment(value)
        root = Path(expanded["path"])
        self.assertEqual(expanded["splits"], {"train": 2, "validation": 1, "test": 1, "regression-test": 1})
        self.assertEqual((root / "words.json").read_bytes(), (Path(base["path"]) / "words.json").read_bytes())
        for split in ["validation", "test", "regression-test"]:
            actual = json.loads((root / (split + ".jsonl")).read_text())
            expected = json.loads((Path(base["path"]) / (split + ".jsonl")).read_text())
            actual.pop("dataset_source_name")
            self.assertEqual(actual, expected)
        self.assertEqual(set(expanded["dependency_bindings"]), {"training", "extra"})
        self.assertEqual(json.loads((root / "quality.json").read_text())["duplicate_training_pcm"], 1)
        another = dataset("another", {"train": [row("another", "another")]})
        next_output = self.root / "next"
        next_output.mkdir()
        second = augment({**value, "output_root": str(next_output),
                          "parameters": {"version": "expanded-again", "sampling_weights": {"another": .3}},
                          "inputs": {"training": expanded, "additions": [another]}})
        self.assertEqual(set(second["dependency_bindings"]), {"training", "extra", "another"})
        self.assertEqual(second["splits"], {"train": 3, "validation": 1, "test": 1, "regression-test": 1})
        newer = dataset("extra-v2", {"train": [row("more", "more"), row("new", "new")]})
        newer["source_name"] = "extra"
        next_version = self.root / "next-version"; next_version.mkdir()
        added_version = augment({**value, "output_root": str(next_version),
            "inputs": {"training": expanded, "additions": [newer]}})
        alias = "extra-" + newer["sha256"][:12]
        self.assertEqual(set(added_version["dependency_bindings"]), {"training", "extra", alias})
        self.assertEqual(added_version["splits"], {"train": 3, "validation": 1, "test": 1, "regression-test": 1})
        report = json.loads((Path(added_version["path"]) / "quality.json").read_text())
        self.assertEqual(report["additional_source_names"], {newer["sha256"]: alias})
        records = [json.loads(line) for line in (Path(added_version["path"]) / "train.jsonl").read_text().splitlines()]
        self.assertEqual([(row["source_id"], row["dataset_source_name"]) for row in records],
                         [("original", "training"), ("new", "extra"), ("more", alias)])
        with self.assertRaisesRegex(ValueError, "already connected"):
            augment({**value, "inputs": {"training": expanded, "additions": [extra]}})
        from executors.speech import native_job
        native_output = self.root / "native"
        job = native_job({"job_id": "native", "assignment_id": 1, "operation": "train", "inputs": {},
                          "output_root": str(native_output), "parameters": {"decoder": "word_embeddings"},
                          "resources": {"gpu_ids": ["0"], "image": "pinned"}}, second, {"path": str(self.root / "model")})
        self.assertEqual({source["name"]: source["sampling_weight"] for source in job["training_config"]["sampling_sources"]},
                         {"training": 1, "extra": .2, "another": .3})
        (Path(extra["path"]) / "test.jsonl").write_text(json.dumps(row("foreign", "foreign test")) + "\n")
        value["inputs"]["additions"] = [artifact("dataset", Path(extra["path"]), format="naim-speech-dataset-v1", source_name="extra")]
        with self.assertRaisesRegex(ValueError, "training rows only"):
            augment(value)


if __name__ == "__main__":
    unittest.main()

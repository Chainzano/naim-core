"""Native package metadata must not become extra training records."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from executor_sdk import artifact
from executors.core import prepare
from executors.core_manifest import build


class NativePreparationTests(unittest.TestCase):
    def test_only_declared_splits_enter_record_conversion(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            output = root / "operation"; output.mkdir()
            for split in ["train", "validation", "test"]:
                (source / (split + ".jsonl")).write_text(json.dumps({"text": split + " document"}) + "\n")
            (source / "words.json").write_text('["not", "records"]')
            (source / "dataset-version.json").write_text('{"format":"metadata only"}')
            data = artifact("dataset", source, format="naim-text-dataset-v1", splits={key: 1 for key in ["train", "validation", "test"]})
            operation = next(value for value in build("example.invalid/runtime@sha256:" + "a" * 64)["operations"] if value["id"] == "prepare")
            params = {key: value["default"] for key, value in operation["parameters"]["properties"].items() if "default" in value}
            environment = {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": "records", "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            with patch.dict(os.environ, environment), patch("executors.core.result") as saved:
                prepare({"parameters": params, "inputs": {"dataset": data}}, output)
            restored = saved.call_args.args[0]["dataset"]
            self.assertEqual(restored["splits"], {"train": 1, "validation": 1, "test": 1})
            for split in restored["splits"]:
                self.assertEqual(json.loads((Path(restored["path"]) / (split + ".jsonl")).read_text()), {"text": split + " document"})

    def test_source_sample_limits_preserve_order_partitions_and_provenance(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            output = root / "operation"; output.mkdir()
            splits = ["train", "validation", "test"]
            for split in splits:
                (source / (split + ".jsonl")).write_text("".join(
                    json.dumps({"text": split + " record " + str(index)}) + "\n" for index in range(8)))
            data = artifact("dataset", source, format="naim-text-dataset-v1", splits={key: 8 for key in splits})
            operation = next(value for value in build("example.invalid/runtime@sha256:" + "a" * 64)["operations"] if value["id"] == "prepare")
            params = {key: value["default"] for key, value in operation["parameters"]["properties"].items() if "default" in value}
            limits = {"train": 3, "validation": 2, "test": 1}
            params["row_limits"] = limits
            environment = {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": "sample", "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            with patch.dict(os.environ, environment), patch("executors.core.result") as saved:
                prepare({"parameters": params, "inputs": {"dataset": data}}, output)
            restored = saved.call_args.args[0]["dataset"]
            self.assertEqual(restored["splits"], limits)
            sample = restored["provenance"]["source_sampling"]
            self.assertEqual(sample["limits"], limits)
            self.assertEqual(sample["source_counts"], {key: 8 for key in splits})
            self.assertEqual(sample["selected_counts"], limits)
            for split, count in limits.items():
                rows = [json.loads(line) for line in (Path(restored["path"]) / (split + ".jsonl")).read_text().splitlines()]
                self.assertEqual(rows, [{"text": split + " record " + str(index)} for index in range(count)])
            for invalid in [{"unknown": 1}, {"train": 0}, {"train": True}, []]:
                with self.subTest(limits=invalid), patch.dict(os.environ, environment):
                    with self.assertRaisesRegex(ValueError, "positive sample limits"):
                        prepare({"parameters": {**params, "row_limits": invalid}, "inputs": {"dataset": data}}, output)

    def check_mixed_records(self, explicit):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); source = root / "source"; source.mkdir()
            output = root / "operation"; output.mkdir()
            assets = source / "assets"; assets.mkdir()
            for split in ["train", "validation", "test"]:
                (assets / (split + ".png")).write_bytes(b"\x89PNG\r\n\x1a\n" + split.encode())
                (assets / (split + ".mp4")).write_bytes(b"\x00\x00\x00\x18ftypmp42" + split.encode())
                name = ("part-" + split if explicit else split) + ".jsonl"
                (source / name).write_text(json.dumps({"text": split + " record",
                    "image": "assets/" + split + ".png", "video": "assets/" + split + ".mp4"}) + "\n")
            if explicit:
                (source / "metadata.json").write_text('{"this":"is not a record split"}')
            data = artifact("dataset", source)
            operation = next(value for value in build("example.invalid/runtime@sha256:" + "a" * 64)["operations"] if value["id"] == "prepare")
            params = {key: value["default"] for key, value in operation["parameters"]["properties"].items() if "default" in value}
            params.update(format="json", file_columns=["image", "video"])
            if explicit: params["record_files"] = {key: ["part-" + key + ".jsonl"] for key in ["train", "validation", "test"]}
            environment = {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": "mixed-records", "NAIM_EXECUTOR_ASSIGNMENT": "1"}
            with patch.dict(os.environ, environment), patch("executors.core.result") as saved:
                prepare({"parameters": params, "inputs": {"dataset": data}}, output)
            restored = saved.call_args.args[0]["dataset"]
            self.assertEqual(restored["splits"], {"train": 1, "validation": 1, "test": 1})
            for split in restored["splits"]:
                row = json.loads((Path(restored["path"]) / (split + ".jsonl")).read_text())
                self.assertEqual(row["text"], split + " record")
                for column, suffix in [("image", ".png"), ("video", ".mp4")]:
                    path = Path(restored["path"]) / row[column]["path"]
                    self.assertEqual(path.read_bytes(), (assets / (split + suffix)).read_bytes())

    def test_json_split_detection_excludes_images_and_video(self):
        self.check_mixed_records(False)

    def test_explicit_records_exclude_auxiliary_json(self):
        self.check_mixed_records(True)


if __name__ == "__main__": unittest.main()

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


if __name__ == "__main__": unittest.main()

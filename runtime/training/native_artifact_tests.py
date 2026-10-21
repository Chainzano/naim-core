"""Check native dataset, mixture and cache adoption without model compute."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from executor_runtime import validate_result
from executor_sdk import checksum
from native_artifact import adopt


class NativeArtifactTests(unittest.TestCase):
    def write(self, root, format, sources=()):
        root.mkdir(parents=True)
        if not sources:
            (root / "clip.wav").write_bytes(b"audio")
        for split in ["train", "validation", "test"]:
            rows = [{"audio_path": "clip.wav", "text": "words", "language": "en",
                     **({"sha256": checksum(root / "clip.wav")} if not sources else {}),
                     **({"dataset_source_name": name} if name else {})} for name in ([item["name"] for item in sources] or [""])]
            (root / (split + ".jsonl")).write_text("".join(json.dumps(row) + "\n" for row in rows))
        if sources: (root / "sources.json").write_text(json.dumps({"sources": list(sources)}))
        files = [{"path": path.name, "size_bytes": path.stat().st_size, "sha256": checksum(path)} for path in sorted(root.iterdir())]
        summary = {item["name"]: {"rows": 1} for item in sources} if sources else {"rows": 1}
        document = {"format": format, "version": root.parent.name, "quality": {"valid": True, "splits": {split: summary for split in ["train", "validation", "test"]}},
            "files": files, "sources": list(sources)}
        marker = root / "dataset-version.json"; marker.write_text(json.dumps(document))
        return {"path": str(root), "kind": "dataset", "format": format, "marker": marker.name, "manifest_sha256": checksum(marker)}

    def run_adopt(self, output, selected, sources=()):
        value = {"job_id": output.name, "assignment_id": 1, "output_root": str(output), "resources": {},
            "parameters": {}, "native_source": selected, "inputs": {"sources": list(sources)}}
        with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": str(output), "NAIM_TRAINING_JOB_ID": value["job_id"], "NAIM_EXECUTOR_ASSIGNMENT": "1"}):
            measured = adopt(value)
            return validate_result({"schema_version": 1, "outputs": {"output": measured}},
                {"outputs": [{"key": "output", "type": "artifact"}]}, output, value["inputs"])["outputs"]["output"]

    def test_native_sources_mixture_and_cache_keep_checked_dependencies(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp).resolve()
            leaves, specs = [], []
            for name in ["first", "second"]:
                output = root / name
                selected = self.write(output / "native-source", "naim-speech-dataset-v1")
                leaves.append(self.run_adopt(output, selected))
                specs.append({"name": name, "sampling_weight": .5, "dataset_artifact": {"manifest_sha256": selected["manifest_sha256"]}})
            mixture_output = root / "mixture"
            mixture_source = self.write(mixture_output / "native-source", "naim-speech-mixture-v1", specs)
            mixture = self.run_adopt(mixture_output, mixture_source, leaves)
            self.assertEqual(mixture["splits"], {"train": 2, "validation": 2, "test": 2})
            self.assertEqual({entry["key"] for entry in mixture["dependencies"]}, {"first", "second"})
            self.assertEqual(mixture["dependency_bindings"]["first"]["sha256"], leaves[0]["sha256"])
            with self.assertRaisesRegex(ValueError, "every native mixture source"):
                self.run_adopt(mixture_output, mixture_source, leaves[:1])
            cache_output = root / "cache"; payload = cache_output / "native-source"; payload.mkdir(parents=True)
            (payload / "features.bin").write_bytes(b"features")
            native = {key: "checked" for key in ["encoder_sha256", "base_config_sha256", "audio_feature_layer", "vocabulary_sha256"]}
            native.update(complete=True, files=[{"path": "features.bin", "sha256": checksum(payload / "features.bin")}])
            marker = payload / "feature-cache.json"; marker.write_text(json.dumps(native))
            cache = self.run_adopt(cache_output, {"path": str(payload), "kind": "cache", "format": "gemma-audio-features-v1",
                "marker": marker.name, "manifest_sha256": checksum(marker)}, [mixture])
            self.assertEqual(cache["dataset_id"], mixture["sha256"])
            self.assertEqual(cache["dependencies"][0]["sha256"], mixture["sha256"])

    def test_native_adoption_rejects_consistently_hashed_duplicate_audio_rows(self):
        with tempfile.TemporaryDirectory() as temp:
            output = Path(temp).resolve() / "adopt"
            selected = self.write(output / "native-source", "naim-speech-dataset-v1")
            root = Path(selected["path"])
            rows = root / "train.jsonl"
            rows.write_text(rows.read_text() * 2)
            marker = root / selected["marker"]
            document = json.loads(marker.read_text())
            document["quality"]["splits"]["train"]["rows"] = 2
            for entry in document["files"]:
                if entry["path"] == rows.name:
                    entry.update(size_bytes=rows.stat().st_size, sha256=checksum(rows))
            marker.write_text(json.dumps(document))
            selected["manifest_sha256"] = checksum(marker)
            with self.assertRaisesRegex(ValueError, "duplicate audio reference"):
                self.run_adopt(output, selected)


if __name__ == "__main__": unittest.main()

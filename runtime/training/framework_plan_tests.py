"""Check generated method paths and speech record routing without model work."""
import json
from pathlib import Path
import tempfile
import unittest

from executor_runtime import validate_manifest
from executors.framework_manifests import forecasting, huggingface, reinforcement, tabular
from executors.speech import native_job
from executors.speech_manifest import build as speech


class FrameworkPlanTests(unittest.TestCase):
    def test_all_declared_framework_paths_end_in_checked_saving(self):
        root = Path(__file__).resolve().parents[2]
        raw = (root / "controller/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(raw[raw.index("(") + 1:raw.rindex(")CATALOG")])
        image = "example.invalid/runtime@sha256:" + "a" * 64
        manifests = [*huggingface(image), tabular(image), reinforcement(image), forecasting(image), speech(image, catalogue)]
        for manifest in manifests:
            validate_manifest(manifest)
            for plan in manifest["plans"]:
                with self.subTest(executor=manifest["id"], plan=plan["id"]):
                    graph = plan["graph"]
                    nodes = {node["id"]: node for node in graph["nodes"]}
                    self.assertEqual(nodes["save"]["type"], "register_model")
                    self.assertTrue(any(edge["source"] == "acceptance" and edge["target"] == "save" for edge in graph["edges"]))
                    for edge in graph["edges"]:
                        self.assertIn(edge["source"], nodes)
                        self.assertIn(edge["target"], nodes)
                    if manifest["id"] == "naim-speech":
                        method = "ctc_lora" if plan["id"].startswith("audio_lora") else "ctc_head"
                        self.assertEqual(nodes["train"]["settings"]["parameters"]["$merge"][-1]["method"], method)
                        self.assertEqual("features" in nodes, method == "ctc_head")

    def test_development_only_sources_do_not_enter_training_sampler(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); data = root / "data"; data.mkdir()
            for split, source in [("train", "training-source"), ("validation", "development-source"), ("test", "test-source")]:
                (data / (split + ".jsonl")).write_text(json.dumps({"audio_path": "audio/clip.wav", "text": "words", "source": source}) + "\n")
            value = {"parameters": {}, "output_root": str(root / "action"), "job_id": "action", "assignment_id": 1,
                     "resources": {"gpu_ids": ["3"], "image": "pinned"}, "inputs": {}, "operation": "train"}
            job = native_job(value, {"path": str(data), "sha256": "data", "splits": {"train": 1, "validation": 1, "test": 1}}, {"path": str(root / "model")})
            config = job["training_config"]
            self.assertEqual([row["name"] for row in config["sampling_sources"]], ["training-source"])
            self.assertEqual(len(config["dataset_sources"]), 3)
            train = json.loads(Path(job["dataset_source"]).read_text())
            self.assertEqual(train["dataset_source_name"], "training-source")


if __name__ == "__main__":
    unittest.main()

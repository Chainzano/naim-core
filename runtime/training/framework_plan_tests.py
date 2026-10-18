"""Check generated method paths and speech record routing without model work."""
import json
from pathlib import Path
import tempfile
import unittest

from executor_runtime import validate_manifest
from executors.framework_manifests import diffusion, forecasting, huggingface, reinforcement, tabular, video
from executors.speech import native_job
from executors.speech_manifest import build as speech
from executors.framework_plans import with_saved_model_plans


class FrameworkPlanTests(unittest.TestCase):
    def test_file_plans_use_no_gpu_allowance_and_import_named_packages(self):
        from executors.core_manifest import build
        manifest = validate_manifest(build("example.invalid/runtime@sha256:" + "a" * 64))
        self.assertTrue(all(plan["budget_hint_hours"] == 0 for plan in manifest["plans"]))
        plan = next(plan for plan in manifest["plans"] if plan["id"] == "import_package")
        self.assertEqual(plan["parameters"]["properties"]["package"]["x-naim-resource"]["collection"], "packages")
        self.assertTrue(all(not operation["resources"]["gpu"] for operation in manifest["operations"]))
        for plan in manifest["plans"]:
            properties = plan["parameters"]["properties"]
            self.assertTrue(set(plan["parameters"].get("x-naim-primary", [])).issubset(properties))
            for edge in plan["graph"]["edges"]:
                self.assertIn(edge["source"], {node["id"] for node in plan["graph"]["nodes"]})
                self.assertIn(edge["target"], {node["id"] for node in plan["graph"]["nodes"]})

    def test_quality_limits_match_the_selected_measure_and_tabular_task(self):
        from jsonschema import Draft7Validator, ValidationError
        plan = tabular("example.invalid/runtime@sha256:" + "a" * 64)["plans"][0]
        values = {"storage": "store01", "node": "buildhost", "gpus": ["0"],
                  "training": {"task": "regression", "feature_columns": ["x"]},
                  "quality_metric": "evaluation.accuracy", "quality_operator": "gte", "quality_target": .9,
                  "dataset_source_type": "huggingface", "dataset_source": "fixture/data", "preparation": {}}
        check = Draft7Validator(plan["parameters"])
        with self.assertRaises(ValidationError): check.validate(values)
        values.update(quality_metric="evaluation.rmse", quality_operator="lte")
        check.validate(values)
        values["quality_operator"] = "gte"
        with self.assertRaises(ValidationError): check.validate(values)

    def test_all_declared_framework_paths_end_in_checked_saving(self):
        root = Path(__file__).resolve().parents[2]
        raw = (root / "controller/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(raw[raw.index("(") + 1:raw.rindex(")CATALOG")])
        image = "example.invalid/runtime@sha256:" + "a" * 64
        manifests = [*huggingface(image), tabular(image), reinforcement(image), forecasting(image), diffusion(image), video(image), speech(image, catalogue)]
        for manifest in manifests:
            with_saved_model_plans(manifest)
            validate_manifest(manifest)
            for plan in manifest["plans"]:
                with self.subTest(executor=manifest["id"], plan=plan["id"]):
                    graph = plan["graph"]
                    fields = plan["parameters"]["properties"]
                    ordered = [name for name in plan["parameters"].get("x-naim-order", []) if name != "*"]
                    self.assertEqual(len(ordered), len(set(ordered)))
                    self.assertTrue(set(ordered).issubset(fields))
                    nodes = {node["id"]: node for node in graph["nodes"]}
                    self.assertEqual(fields["node"]["format"], "naim:cuda-node")
                    if "data-ready" in nodes:
                        self.assertIn("dataset", nodes["data-ready"]["label"])
                    if "model-ready" in nodes:
                        self.assertIn("model", nodes["model-ready"]["label"])
                    if "model_artifact" in fields:
                        self.assertNotIn("model_source", fields)
                        self.assertNotIn("model-source", nodes)
                        self.assertEqual(nodes["saved-model"]["settings"]["artifact_id"], {"$input": "model_artifact"})
                        self.assertTrue(any(edge["source"] == "saved-model" and edge["target"] == "model-ready" for edge in graph["edges"]))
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

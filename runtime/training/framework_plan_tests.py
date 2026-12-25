"""Check generated method paths and speech record routing without model work."""
import json
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

from executor_runtime import validate_manifest
from executors.framework_manifests import diffusion, forecasting, huggingface, reinforcement, tabular, video
from executors.speech import native_job
from executors.speech_manifest import build as speech
from executors.framework_plans import with_saved_model_plans


class FrameworkPlanTests(unittest.TestCase):
    def test_release_manifests_allow_groups_on_every_gpu_training_operation(self):
        from executors.acceptance_manifest import build as acceptance
        from executors.core_manifest import build as files
        from executors.search_manifest import build as search

        root = Path(__file__).resolve().parents[2]
        raw = (root / "control/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(raw[raw.index("(") + 1:raw.rindex(")CATALOG")])
        image = "example.invalid/runtime@sha256:" + "a" * 64
        manifests = [files(image), search(image), acceptance(image), speech(image, catalogue),
                     *huggingface(image), tabular(image), reinforcement(image), forecasting(image),
                     diffusion(image), video(image)]
        expected = {
            "naim-files": ("20", set()),
            "naim-search": ("6", set()),
            "naim-checks": ("5", set()),
            "naim-speech": ("57", {"train", "punctuation_train"}),
            "naim-text": ("8", {"train"}),
            "naim-embeddings": ("8", {"train"}),
            "naim-vision": ("8", {"train"}),
            "naim-tts": ("9", {"train"}),
            "naim-multimodal": ("8", {"train"}),
            "naim-tabular": ("8", {"train"}),
            "naim-reinforcement": ("8", {"train"}),
            "naim-forecasting": ("8", {"train"}),
            "naim-diffusion": ("11", {"train"}),
            "naim-video": ("10", {"train"}),
        }
        self.assertCountEqual([manifest["id"] for manifest in manifests], expected)
        for manifest in manifests:
            with self.subTest(executor=manifest["id"]):
                with_saved_model_plans(manifest)
                validate_manifest(manifest)
                version, trains = expected[manifest["id"]]
                self.assertEqual(manifest["version"], version)
                self.assertEqual({op["id"] for op in manifest["operations"]
                                  if op["category"] == "train" and op["resources"]["gpu"]}, trains)
                self.assertEqual({op["id"] for op in manifest["operations"]
                                  if op["resources"].get("training_group")}, trains)

    def test_reference_retention_requires_a_connected_saved_reference(self):
        from executors.speech import prepare
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            data = root / "data"; data.mkdir()
            model = root / "model"; model.mkdir()
            (model / "asr-config.json").write_text('{"decoder":"word_embeddings"}')
            value = {"parameters": {"decoder": "saved", "reference_retention_weight": .1,
                                    "reference_retention_languages": ["en"]},
                     "operation": "train", "output_root": str(root / "output"),
                     "job_id": "retention", "assignment_id": 1,
                     "resources": {"gpu_ids": ["0"], "image": "pinned"},
                     "inputs": {"dataset": {"path": str(data), "sha256": "data"},
                                "model": {"path": str(model)},
                                "retention_reference": {"path": "checked-reference", "sha256": "reference-id"}}}
            with patch("executors.speech.checked_input", side_effect=lambda request, key: request["inputs"][key]) as checked:
                job = prepare(value)
                self.assertEqual(job["training_config"]["reference_retention_path"], "checked-reference")
                self.assertEqual(job["training_config"]["reference_retention_sha256"], "reference-id")
                self.assertIn("retention_reference", [call.args[1] for call in checked.call_args_list])
                del value["inputs"]["retention_reference"]
                with self.assertRaisesRegex(ValueError, "connect the saved reference"):
                    prepare(value)

    def test_reference_retention_is_declared_in_the_registered_training_contract(self):
        text = Path(__file__).resolve().parents[2].joinpath("control/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(text[text.index("(") + 1:text.rindex(")CATALOG")])
        manifest = speech("example.invalid/runtime@sha256:" + "a" * 64, catalogue)
        validate_manifest(manifest)
        train = next(item for item in manifest["operations"] if item["id"] == "train")
        reference = next(item for item in train["inputs"] if item["key"] == "retention_reference")
        self.assertFalse(reference["required"])
        self.assertEqual(reference["formats"], ["gemma-audio-reader-v1"])
        for key in ("reference_retention_weight", "reference_retention_languages", "reference_retention_temperature"):
            self.assertTrue(train["parameters"]["properties"][key]["description"])

    def test_continuation_uses_the_selected_reader_decoder(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            data = root / "data"; data.mkdir()
            model = root / "model"; model.mkdir()
            for decoder in ["word_embeddings", "subword"]:
                (model / "asr-config.json").write_text(json.dumps({"decoder": decoder}))
                value = {"parameters": {"decoder": "saved"}, "operation": "train",
                    "output_root": str(root / decoder), "job_id": "continuation", "assignment_id": 1,
                    "resources": {"gpu_ids": ["0"], "image": "pinned"}, "inputs": {}}
                dataset = {"path": str(data), "sha256": "data", "format": "naim-speech-dataset-v1"}
                job = native_job(value, dataset, {"path": str(model)})
                self.assertEqual(job["training_config"]["decoder"], decoder)
                self.assertEqual(job["training_config"]["vocabulary_root"], str(model))
                value["parameters"]["reader_initialization"] = "body"
                with self.assertRaisesRegex(ValueError, "full reader initialization"):
                    native_job(value, dataset, {"path": str(model)})
            (model / "asr-config.json").unlink()
            value["parameters"] = {"decoder": "saved"}
            with self.assertRaisesRegex(ValueError, "complete speech reader"):
                native_job(value, dataset, {"path": str(model)})

    def test_registered_calibration_receives_previous_native_output(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); data = root / "data"; data.mkdir()
            value = {"parameters": {}, "operation": "calibrate", "previous_output_root": str(root / "previous"),
                     "output_root": str(root / "current"), "job_id": "calibration", "assignment_id": 2,
                     "resources": {"gpu_ids": ["0"], "image": "pinned"}, "inputs": {}}
            job = native_job(value, {"path": str(data), "sha256": "data"}, {"path": str(root / "model")})
            self.assertEqual(job["training_config"]["calibration_resume_root"], str(root / "previous/native"))

    def test_simulation_plan_has_no_unused_source_storage_selector(self):
        manifest = reinforcement("example.invalid/runtime@sha256:" + "a" * 64)
        for plan in manifest["plans"]:
            self.assertNotIn("storage", plan["parameters"]["properties"])
            self.assertNotIn("storage", plan["parameters"]["required"])

    def test_audio_lora_has_no_frozen_cache_time_setting(self):
        text = Path(__file__).resolve().parents[2].joinpath("control/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(text[text.index("(") + 1:text.rindex(")CATALOG")])
        manifest = speech("example.invalid/runtime@sha256:" + "a" * 64, catalogue)
        for plan in manifest["plans"]:
            frozen = plan["id"].startswith("frozen_reader")
            self.assertNotIn("feature_minutes", plan["parameters"]["properties"])
            self.assertEqual(any(node["id"] == "features" for node in plan["graph"]["nodes"]), frozen)

    def test_independent_speech_checks_do_not_require_training_rows(self):
        from artifact_contract import validate_port
        text = Path(__file__).resolve().parents[2].joinpath("control/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(text[text.index("(") + 1:text.rindex(")CATALOG")])
        manifest = speech("example.invalid/runtime@sha256:" + "a" * 64, catalogue)
        data = {"kind": "dataset", "format": "naim-speech-dataset-v1", "splits": {"train": 0, "validation": 2, "test": 2}}
        for operation in manifest["operations"]:
            ports = [port for port in operation["inputs"] if port["key"] == "dataset"]
            if not ports or "naim-speech-dataset-v1" not in ports[0].get("formats", []):
                continue
            if "train" in ports[0].get("splits", []):
                with self.assertRaisesRegex(ValueError, "nonempty required split"):
                    validate_port(data, ports[0])
            else:
                validate_port(data, ports[0])


    def test_native_mixture_retains_source_roots_weights_and_multiple_caches(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp); data = root / "mixture"; data.mkdir()
            sources, bindings = [], {}
            for index, (name, weight) in enumerate([("first", .6), ("second", .4)]):
                marker = str(index) * 64
                sources.append({"name": name, "sampling_weight": weight,
                    "vocabulary": index == 0, "dataset_artifact": {"manifest_sha256": marker, "version": name}})
                bindings[name] = {"path": str(root / name), "native_manifest_sha256": marker}
            (data / "sources.json").write_text(json.dumps({"sources": sources}))
            for split in ["train", "validation", "test"]:
                (data / (split + ".jsonl")).write_text("".join(json.dumps({"dataset_source_name": item["name"],
                    "audio_path": "audio/clip.wav", "text": "words", "source": "corpus-label"}) + "\n" for item in sources))
            caches = []
            for index in range(2):
                from executor_sdk import artifact, checksum
                cache = root / ("features-" + str(index)); cache.mkdir()
                (cache / "shard").write_bytes(b"features")
                (cache / "feature-cache.json").write_text(json.dumps({"complete": True,
                    "files": [{"path": "shard", "sha256": checksum(cache / "shard")}]}))
                caches.append(artifact("cache", cache, format="gemma-audio-features-v1", dataset_id="mixture-content"))
            value = {"parameters": {}, "output_root": str(root / "action"), "job_id": "action", "assignment_id": 1,
                "resources": {"gpu_ids": ["0"], "image": "pinned"}, "inputs": {"features": caches}, "operation": "train"}
            dataset = {"path": str(data), "sha256": "mixture-content", "format": "naim-speech-mixture-v1",
                "dependency_bindings": bindings, "splits": {"train": 2, "validation": 2, "test": 2}}
            import os
            with patch.dict(os.environ, {"NAIM_EXECUTOR_OUTPUT": value["output_root"],
                                         "NAIM_TRAINING_JOB_ID": value["job_id"], "NAIM_EXECUTOR_ASSIGNMENT": "1"}), \
                    patch("executors.speech.checked_input") as checked:
                job = native_job(value, dataset, {"path": str(root / "model")})
                checked.assert_called_once_with(value, "features")
            config = job["training_config"]
            self.assertEqual(config["sampling_sources"], [{"name": "first", "sampling_weight": .6}, {"name": "second", "sampling_weight": .4}])
            self.assertEqual([item["dataset_root"] for item in config["dataset_sources"]], [str(root / "first"), str(root / "second")])
            self.assertEqual(config["feature_cache_paths"], [item["path"] for item in caches])
            self.assertEqual(json.loads(Path(job["dataset_source"]).read_text().splitlines()[0])["dataset_source_name"], "first")
            dataset["dependency_bindings"]["first"]["native_manifest_sha256"] = "changed"
            with self.assertRaisesRegex(ValueError, "native source dependency"):
                native_job(value, dataset, {"path": str(root / "model")})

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
        raw = (root / "control/src/training/training_workflow_catalog.inc").read_text()
        catalogue = json.loads(raw[raw.index("(") + 1:raw.rindex(")CATALOG")])
        image = "example.invalid/runtime@sha256:" + "a" * 64
        manifests = [*huggingface(image), tabular(image), reinforcement(image), forecasting(image), diffusion(image), video(image), speech(image, catalogue)]
        for manifest in manifests:
            with_saved_model_plans(manifest)
            validate_manifest(manifest)
            for plan in manifest["plans"]:
                with self.subTest(executor=manifest["id"], plan=plan["id"]):
                    graph = plan["graph"]
                    for node in graph["nodes"]:
                        if node["type"] != "runtime.self.train":
                            self.assertNotIn("max_minutes", node["settings"])
                    self.assertNotIn("test_minutes", plan["parameters"]["properties"])
                    self.assertNotIn("calibration_minutes", plan["parameters"]["properties"])
                    fields = plan["parameters"]["properties"]
                    ordered = [name for name in plan["parameters"].get("x-naim-order", []) if name != "*"]
                    self.assertEqual(len(ordered), len(set(ordered)))
                    self.assertTrue(set(ordered).issubset(fields))
                    nodes = {node["id"]: node for node in graph["nodes"]}
                    self.assertEqual(nodes["model-report"]["type"], "model_report")
                    self.assertTrue(any(edge["source"] == "save" and edge["target"] == "model-report" and
                                        edge["targetHandle"] == "after" for edge in graph["edges"]))
                    if plan["id"].endswith("_saved_model"):
                        self.assertEqual(fields["model_artifact"]["x-naim-resource"]["match"]["family"], manifest["families"])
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

    def test_saved_tts_plan_selects_every_model_role_and_keeps_source_plans(self):
        manifest = next(item for item in huggingface("example.invalid/runtime@sha256:" + "a" * 64) if item["id"] == "naim-tts")
        original = json.loads(json.dumps(manifest["plans"]))
        with_saved_model_plans(manifest)
        validate_manifest(manifest)
        for plan in manifest["plans"]:
            if not plan["id"].endswith("_saved_model"):
                self.assertIn(plan, original)
                continue
            fields = plan["parameters"]["properties"]
            for role in ["model", "speaker", "vocoder"]:
                self.assertIn(role + "_artifact", fields)
                self.assertIn(role + "_artifact", plan["parameters"]["required"])
                self.assertNotIn(role + "_source", fields)
                self.assertNotIn(role + "_revision", fields)
            self.assertFalse(any(node["type"] == "runtime.naim-files.fetch_model" for node in plan["graph"]["nodes"]))
            for role in ["model", "speaker", "vocoder"]:
                self.assertTrue(any(edge["source"] == "saved-" + role and edge["target"] == role + "-ready" for edge in plan["graph"]["edges"]))
            if plan["id"].endswith("_saved_data_saved_model"):
                self.assertNotIn("storage", fields)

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

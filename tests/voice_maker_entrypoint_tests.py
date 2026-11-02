import importlib.util
import pathlib
import tempfile
import unittest
from unittest import mock


REPO_ROOT = pathlib.Path(__file__).resolve().parents[1]
ENTRYPOINT_PATH = REPO_ROOT / "runtime" / "voice-maker" / "entrypoint.py"


def load_entrypoint():
    spec = importlib.util.spec_from_file_location(
        "voice_maker_entrypoint_under_test", ENTRYPOINT_PATH
    )
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


class VoiceMakerEntrypointTests(unittest.TestCase):
    def test_model_service_rejects_a_public_key_mount_before_startup(self):
        module = load_entrypoint()
        with (
            mock.patch.dict(module.os.environ, {
                "NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE": "/private/service-key"
            }, clear=True),
            mock.patch.object(module, "_run_services") as run,
        ):
            with self.assertRaisesRegex(ValueError, "key path"):
                module.main()
            run.assert_not_called()

    def test_missing_qwen_dependency_does_not_change_the_selected_engine(self):
        module = load_entrypoint()
        with (
            mock.patch.dict(module.os.environ, {}, clear=True),
            mock.patch.object(module, "ENGINE", "qwen3-tts"),
            mock.patch.object(module.importlib.util, "find_spec", return_value=None),
            mock.patch.object(module, "_run_services") as run,
            mock.patch.object(module.os, "execv") as execute,
        ):
            with self.assertRaisesRegex(RuntimeError, "configured Qwen3-TTS"):
                module.main()
            run.assert_not_called()
            execute.assert_not_called()

    def test_qwen_keeps_the_isolated_service_owner_when_dependencies_exist(self):
        module = load_entrypoint()
        with (
            mock.patch.dict(module.os.environ, {}, clear=True),
            mock.patch.object(module, "ENGINE", "qwen3-tts"),
            mock.patch.object(module.importlib.util, "find_spec", return_value=object()),
            mock.patch.object(module, "_run_services", return_value=17) as run,
        ):
            self.assertEqual(module.main(), 17)
            run.assert_called_once_with()

    def test_omnivoice_does_not_need_qwen_dependencies(self):
        module = load_entrypoint()
        with (
            mock.patch.dict(module.os.environ, {}, clear=True),
            mock.patch.object(module, "ENGINE", "omnivoice"),
            mock.patch.object(module.importlib.util, "find_spec") as find,
            mock.patch.object(module, "_run_services", return_value=23) as run,
        ):
            self.assertEqual(module.main(), 23)
            run.assert_called_once_with()
            find.assert_not_called()

    def test_omnivoice_keeps_inference_on_loopback_behind_the_model_edge(self):
        module = load_entrypoint()
        server, edge = mock.Mock(), mock.Mock()
        edge.poll.return_value = 0
        edge.returncode = 0
        with (
            mock.patch.dict(module.os.environ, {}, clear=True),
            mock.patch.object(module, "ENGINE", "omnivoice"),
            mock.patch.object(module.signal, "signal"),
            mock.patch.object(module.subprocess, "Popen", side_effect=[server, edge]) as launch,
        ):
            self.assertEqual(module._run_services(), 0)
        self.assertEqual(launch.call_count, 2)
        first, second = launch.call_args_list
        self.assertEqual(first.args[0], [module.sys.executable, module.SERVER])
        self.assertEqual(first.kwargs["env"]["HOST"], "127.0.0.1")
        self.assertEqual(first.kwargs["env"]["PORT"], "18153")
        self.assertNotIn("NAIM_VOICE_MAKER_SERVICE_TOKEN_FILE", first.kwargs["env"])
        self.assertEqual(second.args[0], [module.sys.executable, module.MODEL_EDGE])
        self.assertEqual(
            second.kwargs["env"]["NAIM_VOICE_MAKER_INTERNAL_URL"],
            "http://127.0.0.1:18153",
        )

    def test_deploy_config_finds_package_without_importing_it(self):
        module = load_entrypoint()
        with tempfile.TemporaryDirectory() as directory:
            package_root = pathlib.Path(directory) / "vllm_omni"
            deploy_root = package_root / "deploy"
            deploy_root.mkdir(parents=True)
            (deploy_root / "qwen3_tts.yaml").write_text(
                "stages:\n  - stage_id: 0\nconnectors:\n"
                "  connector_of_shared_memory:\n    extra: {}\n",
                encoding="utf-8",
            )
            package = mock.Mock(submodule_search_locations=[str(package_root)])
            environment = {
                "QWEN3_TTS_CODEC_CHUNK_FRAMES": "4",
                "QWEN3_TTS_CODEC_CHUNK_RAMP": "[4]",
                "QWEN3_TTS_ACTIVE_STREAM_WINDOW": "1",
            }
            yaml_module = mock.Mock()
            yaml_module.safe_load.return_value = {
                "stages": [{"stage_id": 0}],
                "connectors": {
                    "connector_of_shared_memory": {"extra": {}}
                },
            }
            yaml_module.safe_dump.return_value = "rendered: true\n"
            with mock.patch.object(
                module.importlib.util, "find_spec", return_value=package
            ), mock.patch.dict(module.os.environ, environment, clear=True), mock.patch.dict(
                module.sys.modules, {"vllm_omni": None, "yaml": yaml_module}
            ):
                output = module._deploy_config(pathlib.Path(directory) / "resolved.yaml")
                self.assertTrue(output.is_file())
                self.assertEqual(output.stat().st_mode & 0o777, 0o600)
                self.assertEqual(output.read_text(), "rendered: true\n")
                with self.assertRaises(FileExistsError):
                    module._deploy_config(output)

            self.assertIsNone(module.sys.modules.get("vllm_omni"))

    def test_failed_backend_start_removes_its_private_deploy_folder(self):
        module = load_entrypoint()
        paths = []

        def prepared(path):
            path.write_text("synthetic deployment\n")
            paths.append(path)
            return path

        with (
            mock.patch.dict(module.os.environ, {}, clear=True),
            mock.patch.object(module, "ENGINE", "qwen3-tts"),
            mock.patch.object(module, "_deploy_config", side_effect=prepared),
            mock.patch.object(module.subprocess, "Popen", side_effect=OSError("synthetic failure")),
        ):
            with self.assertRaisesRegex(OSError, "synthetic failure"):
                module._run_services()
        self.assertEqual(len(paths), 1)
        self.assertFalse(paths[0].parent.exists())

    def test_total_gpu_budget_is_shared_between_stages(self):
        module = load_entrypoint()
        config = {
            "stages": [
                {"stage_id": 0, "name": "text", "max_model_len": 4096},
                {"stage_id": 1, "name": "audio", "max_model_len": 65536},
            ]
        }

        result = module._apply_runtime_limits(
            config,
            {
                "QWEN3_TTS_TOTAL_GPU_MEMORY_UTILIZATION": "0.24",
                "QWEN3_TTS_MAX_NUM_SEQS": "3",
                "QWEN3_TTS_STAGE_KV_CACHE_MEMORY_MB": '{"0": 2560}',
            },
        )

        self.assertIs(result, config)
        self.assertEqual(result["stages"][0]["gpu_memory_utilization"], 0.12)
        self.assertEqual(result["stages"][1]["gpu_memory_utilization"], 0.12)
        self.assertEqual(result["stages"][0]["max_num_seqs"], 3)
        self.assertEqual(result["stages"][1]["max_num_seqs"], 3)
        self.assertEqual(result["stages"][0]["max_num_batched_tokens"], 512)
        self.assertNotIn("max_num_batched_tokens", result["stages"][1])
        self.assertEqual(
            result["stages"][0]["kv_cache_memory_bytes"], 2560 * 1024 * 1024
        )
        self.assertNotIn("kv_cache_memory_bytes", result["stages"][1])

    def test_runtime_limits_reject_missing_stages(self):
        module = load_entrypoint()
        with self.assertRaisesRegex(ValueError, "at least one stage"):
            module._apply_runtime_limits({"stages": []}, {})

    def test_runtime_limits_reject_invalid_total_budget(self):
        module = load_entrypoint()
        with self.assertRaisesRegex(ValueError, "range"):
            module._apply_runtime_limits(
                {"stages": [{}]},
                {"QWEN3_TTS_TOTAL_GPU_MEMORY_UTILIZATION": "1.2"},
            )

    def test_streaming_tuning_updates_connector_and_graph_sizes(self):
        module = load_entrypoint()
        config = {
            "connectors": {
                "connector_of_shared_memory": {"extra": {"codec_streaming": False}}
            }
        }

        result = module._apply_streaming_tuning(
            config,
            {
                "QWEN3_TTS_CODEC_CHUNK_FRAMES": "8",
                "QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES": "1",
                "QWEN3_TTS_CODEC_LEFT_CONTEXT_FRAMES": "72",
                "QWEN3_TTS_CODEC_CHUNK_RAMP": "[1, 2, 4, 8]",
            },
        )

        extra = result["connectors"]["connector_of_shared_memory"]["extra"]
        self.assertTrue(extra["codec_streaming"])
        self.assertEqual(extra["codec_chunk_frames"], 8)
        self.assertEqual(extra["initial_codec_chunk_frames"], 1)
        self.assertEqual(extra["codec_chunk_ramp"], [1, 2, 4, 8])
        self.assertEqual(extra["codec_left_context_frames"], 72)
        self.assertEqual(
            extra["decode_cudagraph_capture_sizes"],
            [8, 73, 74, 76, 80, 152],
        )
        self.assertNotIn("active_stream_window", result)

    def test_streaming_tuning_defaults_to_a_stable_first_audio_window(self):
        module = load_entrypoint()
        config = {
            "connectors": {"connector_of_shared_memory": {"extra": {}}}
        }

        result = module._apply_streaming_tuning(config, {})

        extra = result["connectors"]["connector_of_shared_memory"]["extra"]
        self.assertEqual(extra["codec_chunk_frames"], 8)
        self.assertEqual(extra["initial_codec_chunk_frames"], 1)
        self.assertEqual(extra["codec_chunk_ramp"], [1, 2, 4, 8])
        self.assertEqual(
            extra["decode_cudagraph_capture_sizes"],
            [8, 73, 74, 76, 80, 152],
        )

    def test_streaming_tuning_rejects_initial_chunk_larger_than_steady_chunk(self):
        module = load_entrypoint()
        config = {
            "connectors": {"connector_of_shared_memory": {"extra": {}}}
        }
        with self.assertRaisesRegex(ValueError, "INITIAL_CODEC_CHUNK_FRAMES"):
            module._apply_streaming_tuning(
                config,
                {
                    "QWEN3_TTS_CODEC_CHUNK_FRAMES": "5",
                    "QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES": "6",
                    "QWEN3_TTS_CODEC_CHUNK_RAMP": "[1, 2, 4, 5]",
                },
            )

    def test_runtime_limits_reject_invalid_stage_kv_cache_object(self):
        module = load_entrypoint()
        with self.assertRaisesRegex(ValueError, "JSON object"):
            module._apply_runtime_limits(
                {"stages": [{"stage_id": 0}]},
                {"QWEN3_TTS_STAGE_KV_CACHE_MEMORY_MB": "[]"},
            )

    def test_runtime_limits_size_default_stage_zero_cache_for_active_streams(self):
        module = load_entrypoint()
        config = {
            "stages": [
                {"stage_id": 0, "max_model_len": 4096},
                {"stage_id": 1, "max_model_len": 65536},
            ]
        }

        result = module._apply_runtime_limits(
            config,
            {
                "QWEN3_TTS_ACTIVE_STREAM_WINDOW": "2",
                "QWEN3_TTS_MAX_NUM_SEQS": "4",
            },
        )

        self.assertEqual(
            result["stages"][0]["kv_cache_memory_bytes"], 1280 * 1024 * 1024
        )
        self.assertNotIn("kv_cache_memory_bytes", result["stages"][1])

    def test_runtime_limits_keep_capacity_for_four_active_streams(self):
        module = load_entrypoint()
        config = {"stages": [{"stage_id": 0, "max_model_len": 4096}]}

        result = module._apply_runtime_limits(
            config,
            {
                "QWEN3_TTS_ACTIVE_STREAM_WINDOW": "4",
                "QWEN3_TTS_MAX_NUM_SEQS": "4",
            },
        )

        self.assertEqual(
            result["stages"][0]["kv_cache_memory_bytes"], 2304 * 1024 * 1024
        )

    def test_runtime_limits_reject_invalid_active_stream_window(self):
        module = load_entrypoint()
        with self.assertRaisesRegex(ValueError, "ACTIVE_STREAM_WINDOW"):
            module._apply_runtime_limits(
                {"stages": [{"stage_id": 0}]},
                {"QWEN3_TTS_ACTIVE_STREAM_WINDOW": "0"},
            )

    def test_runtime_limits_reject_oversized_stage_batch_limit(self):
        module = load_entrypoint()
        with self.assertRaisesRegex(ValueError, "max_num_seqs"):
            module._apply_runtime_limits(
                {"stages": [{"stage_id": 0, "max_model_len": 100}]},
                {
                    "QWEN3_TTS_MAX_NUM_SEQS": "2",
                    "QWEN3_TTS_STAGE_MAX_NUM_BATCHED_TOKENS": '{"0": 201}',
                },
            )

    def test_streaming_tuning_rejects_chunk_ramp_above_steady_size(self):
        module = load_entrypoint()
        config = {
            "connectors": {"connector_of_shared_memory": {"extra": {}}}
        }
        with self.assertRaisesRegex(ValueError, "CODEC_CHUNK_RAMP"):
            module._apply_streaming_tuning(
                config,
                {
                    "QWEN3_TTS_CODEC_CHUNK_FRAMES": "8",
                    "QWEN3_TTS_CODEC_CHUNK_RAMP": "[1, 4, 9]",
                },
            )

    def test_streaming_tuning_rejects_ramp_that_bypasses_initial_buffer(self):
        module = load_entrypoint()
        config = {
            "connectors": {"connector_of_shared_memory": {"extra": {}}}
        }
        with self.assertRaisesRegex(ValueError, "first entry"):
            module._apply_streaming_tuning(
                config,
                {
                    "QWEN3_TTS_CODEC_CHUNK_FRAMES": "8",
                    "QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES": "4",
                    "QWEN3_TTS_CODEC_CHUNK_RAMP": "[1, 4, 8]",
                },
            )

    def test_streaming_tuning_rejects_ramp_with_a_steady_state_cliff(self):
        module = load_entrypoint()
        config = {
            "connectors": {"connector_of_shared_memory": {"extra": {}}}
        }
        with self.assertRaisesRegex(ValueError, "last entry"):
            module._apply_streaming_tuning(
                config,
                {
                    "QWEN3_TTS_CODEC_CHUNK_FRAMES": "8",
                    "QWEN3_TTS_INITIAL_CODEC_CHUNK_FRAMES": "4",
                    "QWEN3_TTS_CODEC_CHUNK_RAMP": "[4, 4]",
                },
            )


if __name__ == "__main__":
    unittest.main()

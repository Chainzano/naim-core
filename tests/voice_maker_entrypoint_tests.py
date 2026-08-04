import importlib.util
import pathlib
import unittest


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
            [8, 73, 74, 76, 80, 152, 325],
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
        self.assertEqual(extra["initial_codec_chunk_frames"], 8)
        self.assertEqual(extra["codec_chunk_ramp"], [8, 8])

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

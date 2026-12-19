R"TEMPLATES({
  "llm": {
    "desired_state_v2": {
      "version": 2,
      "plane_name": "new-plane",
      "plane_mode": "llm",
      "protected": false,
      "model": {
        "source": {"type": "library"},
        "materialization": {
          "mode": "prepare_on_worker",
          "desired_output_format": "gguf",
          "quantization": "base",
          "keep_source": false,
          "writeback": {"enabled": true, "if_missing": true}
        },
        "served_model_name": "new-plane"
      },
      "runtime": {
        "engine": "llama.cpp",
        "gpu_backend": "cuda",
        "workers": 1,
        "max_model_len": 8192,
        "max_num_seqs": 8,
        "gpu_memory_utilization": 0.85,
        "enable_prefix_caching": true
      },
      "infer": {"replicas": 1},
      "placement": {"execution_node": "local-hostd"},
      "network": {
        "gateway_port": 18084,
        "inference_port": 18094,
        "server_name": "new-plane.local"
      },
      "resources": {
        "worker": {
          "placement_mode": "auto",
          "share_mode": "exclusive",
          "gpu_fraction": 1.0,
          "memory_cap_mb": 24576
        },
        "shared_disk_gb": 40
      },
      "interaction": {
        "system_prompt": "You are a helpful AI assistant. Reply clearly, concisely, and follow the user's instructions.",
        "response_streaming_enabled": true,
        "action_explanations_enabled": false,
        "thinking_enabled": false,
        "reasoning_summaries_enabled": false,
        "intermediate_output_enabled": false,
        "response_protocol": "default",
        "default_response_language": "ru",
        "supported_response_languages": ["en", "de", "uk", "ru"],
        "follow_user_language": true
      }
    },
    "missing": [
      "/model/source/ref", "/model/materialization/source_node_name",
      "/model/materialization/source_paths"
    ]
  },
  "compute": {
    "desired_state_v2": {
      "version": 2,
      "plane_name": "new-plane",
      "plane_mode": "compute",
      "protected": false,
      "runtime": {
        "engine": "custom",
        "gpu_backend": "cuda",
        "workers": 1,
        "max_model_len": 8192,
        "max_num_seqs": 8,
        "gpu_memory_utilization": 0.85
      },
      "placement": {"execution_node": "local-hostd"},
      "network": {
        "gateway_port": 18084,
        "inference_port": 18094,
        "server_name": "new-plane.local"
      },
      "resources": {
        "worker": {
          "placement_mode": "auto",
          "share_mode": "exclusive",
          "gpu_fraction": 1.0,
          "memory_cap_mb": 24576
        },
        "shared_disk_gb": 40
      }
    },
    "missing": []
  }
})TEMPLATES"

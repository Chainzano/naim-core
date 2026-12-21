#include "naim/runtime/infer/runtime/infer_readiness_policy.h"
#include "naim/runtime/infer/runtime/infer_replica_support.h"
#include "naim/runtime/infer/runtime/llama_prompt_cache_policy.h"
#include "naim/runtime/infer/runtime/vllm_launch_argument_builder.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void Expect(bool condition, const std::string &message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void LlamaReplicaDoesNotRequireReplicaTopology() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "llama.cpp";

  for (const auto* backend : {"llama-server", "llama-rpc-head"}) {
    Expect(!naim::infer::RuntimeStatusRequiresReplicaTopologyReady(config, backend),
           "a llama.cpp replica should not gate its own status on replica topology");
  }
  std::cout << "ok: infer-readiness-llama-replica\n";
}

void LlamaGatewayRequiresReplicaTopology() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "llama.cpp";
  config.replica_upstreams.push_back("http://infer-a:18087");

  Expect(naim::infer::RuntimeStatusRequiresReplicaTopologyReady(
             config, "llama-gateway"),
         "the llama.cpp gateway should gate status on replica topology");
  std::cout << "ok: infer-readiness-llama-gateway\n";
}

void LlamaReplicaTopologyFollowsLocalInference() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "llama.cpp";
  config.control_root = "/nonexistent/naim-control";
  config.worker_group = {
      {"expected_workers", 1},
      {"members", nlohmann::json::array({{{"name", "worker-plane-b"}, {"enabled", true}}})},
  };

  const auto ready = naim::infer::replica_support::InspectReplicaTopology(config, true);
  Expect(ready.replica_groups_expected == 1 && ready.replica_groups_ready == 1 &&
             ready.replica_groups_degraded == 0,
         "a ready llama.cpp replica must report one ready replica group");
  Expect(ready.api_endpoints_expected == 1 && ready.api_endpoints_ready == 1,
         "a ready llama.cpp replica must report its llama-server as one ready endpoint");
  Expect(ready.degraded_reasons.empty(), "a ready llama.cpp replica must have no degraded reason");

  const auto starting = naim::infer::replica_support::InspectReplicaTopology(config, false);
  Expect(starting.replica_groups_ready == 0 && starting.replica_groups_degraded == 1 &&
             starting.api_endpoints_expected == 1 && starting.api_endpoints_ready == 0,
         "a llama.cpp replica without inference must report one degraded replica group");
  Expect(starting.degraded_reasons == std::vector<std::string>{"no_ready_replicas"},
         "a llama.cpp replica without inference must give the no_ready_replicas reason");
  std::cout << "ok: infer-topology-llama-replica\n";
}

void LlamaGatewayTopologyUsesObservedHealth() {
  using naim::infer::replica_support::InspectReplicaTopology;
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "llama.cpp";
  config.replica_upstreams = {"http://infer-a:18285", "http://infer-b:18286"};

  const auto unknown = InspectReplicaTopology(config, true);
  Expect(unknown.replica_groups_expected == 2 && unknown.replica_groups_observed == 0 &&
             unknown.replica_groups_ready == 0 && unknown.replica_groups_degraded == 0,
         "configured but unobserved replicas are not ready or degraded");
  Expect(unknown.degraded_reasons == std::vector<std::string>{"replica_health_unobserved"},
         "gateway reports unknown before its first probe");

  const auto first_probe = InspectReplicaTopology(config, true, {{config.replica_upstreams[1]}, 1, 1});
  Expect(first_probe.replica_groups_ready == 1 && first_probe.replica_groups_degraded == 0,
         "an unobserved endpoint must not count as unhealthy");

  const auto none = InspectReplicaTopology(config, false, {{}, 2, 1});
  Expect(none.replica_groups_ready == 0 && none.replica_groups_degraded == 2 &&
             none.api_endpoints_expected == 2 && none.api_endpoints_ready == 0,
         "both observed unavailable replicas must count as degraded");
  Expect(none.degraded_reasons == std::vector<std::string>{"no_ready_replicas"},
         "zero ready replicas have a distinct status reason");

  const auto partial = InspectReplicaTopology(config, true, {{config.replica_upstreams[1]}, 2, 1});
  Expect(partial.replica_groups_ready == 1 && partial.replica_groups_degraded == 1 &&
             partial.api_endpoints_ready == 1 &&
             partial.ready_replica_base_urls == std::vector<std::string>{config.replica_upstreams[1]},
         "only the observed healthy endpoint is ready");

  const auto full = InspectReplicaTopology(config, true, {config.replica_upstreams, 2, 1});
  Expect(full.replica_groups_ready == 2 && full.replica_groups_degraded == 0 &&
             full.api_endpoints_ready == 2 && full.degraded_reasons.empty(),
         "both healthy endpoints restore full readiness");
  std::cout << "ok: infer-topology-llama-gateway-observed-health\n";
}

void LlamaGatewayLoadsOnlyFreshMatchingHealth() {
  namespace fs = std::filesystem;
  using naim::infer::replica_support::LoadReplicaHealthSnapshot;
  using naim::infer::replica_support::SaveReplicaHealthSnapshot;
  const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
  const auto path = fs::temp_directory_path() / ("naim-replica-health-" + std::to_string(suffix));
  Expect(fs::create_directory(path), "cannot make the replica health fixture directory");
  naim::infer::RuntimeConfig config;
  config.control_root = path.string();
  config.replica_upstreams = {"http://infer-a:18285", "http://infer-b:18286"};
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  Expect(LoadReplicaHealthSnapshot(config).observed_replicas == 0,
         "a missing snapshot leaves the gateway health unobserved");
  SaveReplicaHealthSnapshot(config, {{config.replica_upstreams[1]}, 2, now});
  const auto fresh = LoadReplicaHealthSnapshot(config);
  Expect(fresh.observed_replicas == 2 &&
             fresh.ready_upstreams == std::vector<std::string>{config.replica_upstreams[1]},
         "the saved health snapshot must preserve the identity of the ready replica");
  auto different = config;
  different.replica_upstreams[0] = "http://infer-c:18287";
  Expect(LoadReplicaHealthSnapshot(different).observed_replicas == 0,
         "a changed replica configuration must not inherit stale health");
  SaveReplicaHealthSnapshot(config, {{"http://infer-c:18287"}, 2, now});
  Expect(LoadReplicaHealthSnapshot(config).observed_replicas == 0,
         "a snapshot with an unconfigured endpoint must be rejected");
  SaveReplicaHealthSnapshot(config, {config.replica_upstreams, 2, now - 10000});
  Expect(LoadReplicaHealthSnapshot(config).observed_replicas == 0,
         "an expired snapshot must not report ready replicas");
  fs::remove(path / "replica-health.json");
  fs::remove(path);
}

void LocalRuntimeRequiresReplicaTopologyByDefault() {
  naim::infer::RuntimeConfig config;

  Expect(
      naim::infer::RuntimeStatusRequiresReplicaTopologyReady(config, "llama"),
      "non-leaf runtime should preserve topology readiness gating");
  std::cout << "ok: infer-readiness-default\n";
}

void VllmMpRuntimeDoesNotRequireNaimReplicaTopology() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "vllm";
  config.distributed_backend = "mp";

  Expect(
      !naim::infer::RuntimeStatusRequiresReplicaTopologyReady(config, "vllm"),
      "vLLM mp runtime should use gateway health rather than NAIM worker "
      "topology");
  std::cout << "ok: infer-readiness-vllm-mp\n";
}

void VllmLaunchArgumentsAreUnique() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "vllm";
  config.distributed_backend = "mp";
  config.language_model_only = true;
  config.enable_auto_tool_choice = true;
  config.enable_expert_parallel = true;
  config.tool_call_parser = "qwen3_xml";
  config.max_num_batched_tokens = 4096;
  config.speculative_config = {
      {"method", "mtp"},
      {"num_speculative_tokens", 1},
  };
  config.compilation_config = {
      {"mode", 0},
      {"cudagraph_mode", "FULL_DECODE_ONLY"},
  };
  const auto args = naim::infer::VllmLaunchArgumentBuilder{}.Build(
      config, "/models/qwen", std::optional<std::string>("qwen"), false, false);
  Expect(std::count(args.begin(), args.end(), "--enable-prefix-caching") == 1,
         "vLLM prefix caching must be enabled by default");
  Expect(std::find(args.begin(), args.end(), "--no-enable-prefix-caching") ==
             args.end(),
         "vLLM enabled prefix caching must not also be disabled");
  Expect(std::count(args.begin(), args.end(), "--language-model-only") == 1,
         "vLLM launch arguments should contain language-model-only once");
  Expect(std::count(args.begin(), args.end(), "--enable-expert-parallel") == 1,
         "vLLM launch arguments should contain expert parallel once");
  Expect(std::count(args.begin(), args.end(), "--tool-call-parser") == 1,
         "vLLM launch arguments should contain tool-call-parser once");
  Expect(std::count(args.begin(), args.end(), "--speculative-config") == 1,
         "vLLM launch arguments should contain speculative-config once");
  Expect(std::count(args.begin(), args.end(), "--compilation-config") == 1,
         "vLLM launch arguments should contain compilation-config once");
  const auto batched_tokens =
      std::find(args.begin(), args.end(), "--max-num-batched-tokens");
  Expect(batched_tokens != args.end() &&
             std::next(batched_tokens) != args.end() &&
             *std::next(batched_tokens) == "4096",
         "vLLM launch arguments should preserve max-num-batched-tokens");
  const auto speculative =
      std::find(args.begin(), args.end(), "--speculative-config");
  Expect(speculative != args.end() && std::next(speculative) != args.end() &&
             nlohmann::json::parse(*std::next(speculative)) ==
                 config.speculative_config,
         "vLLM speculative config should preserve its JSON contract");
  const auto compilation =
      std::find(args.begin(), args.end(), "--compilation-config");
  Expect(compilation != args.end() && std::next(compilation) != args.end() &&
             nlohmann::json::parse(*std::next(compilation)) ==
                 config.compilation_config,
         "vLLM compilation config should preserve its JSON contract");
  Expect(std::find(args.begin(), args.end(), "--tokenizer-mode") == args.end(),
         "vLLM tokenizer mode must be omitted when it is auto");
  config.tokenizer_mode = "inkling";
  const auto inkling_args = naim::infer::VllmLaunchArgumentBuilder{}.Build(
      config, "/models/inkling", std::optional<std::string>("inkling"), false, false);
  const auto tokenizer_mode =
      std::find(inkling_args.begin(), inkling_args.end(), "--tokenizer-mode");
  Expect(tokenizer_mode != inkling_args.end() &&
             std::next(tokenizer_mode) != inkling_args.end() &&
             *std::next(tokenizer_mode) == "inkling",
         "vLLM launch arguments should preserve the tokenizer mode");
  Expect(std::find(inkling_args.begin(), inkling_args.end(),
                  "--reasoning-config") == inkling_args.end(),
         "vLLM reasoning config must be omitted without an end text");
  auto ended = config;
  ended.reasoning_parser = "inkling";
  ended.reasoning_end_text = "I must answer now.";
  const auto ended_args = naim::infer::VllmLaunchArgumentBuilder{}.Build(
      ended, "/models/inkling", std::optional<std::string>("inkling"), false,
      false);
  const auto reasoning =
      std::find(ended_args.begin(), ended_args.end(), "--reasoning-config");
  Expect(reasoning != ended_args.end() &&
             std::next(reasoning) != ended_args.end() &&
             nlohmann::json::parse(*std::next(reasoning)) ==
                 nlohmann::json{{"reasoning_end_str",
                                 "\n\nI must answer now.\n<|end_message|>"}},
         "vLLM reasoning config should end with the Inkling end marker");
  ended.reasoning_parser = "deepseek_r1";
  const auto think_args = naim::infer::VllmLaunchArgumentBuilder{}.Build(
      ended, "/models/other", std::optional<std::string>("other"), false,
      false);
  const auto think = std::find(think_args.begin(), think_args.end(),
                               "--reasoning-config");
  Expect(think != think_args.end() && std::next(think) != think_args.end() &&
             nlohmann::json::parse(*std::next(think)) ==
                 nlohmann::json{{"reasoning_end_str",
                                 "\n\nI must answer now.\n</think>"}},
         "vLLM reasoning config should end with the think end marker");
  ended.reasoning_parser.clear();
  const auto plain_args = naim::infer::VllmLaunchArgumentBuilder{}.Build(
      ended, "/models/other", std::optional<std::string>("other"), false,
      false);
  Expect(std::find(plain_args.begin(), plain_args.end(),
                  "--reasoning-config") == plain_args.end(),
         "vLLM without a reasoning parser has no reasoning end to close");
  std::cout << "ok: infer-vllm-launch-arguments-unique\n";
}

void VllmPrefixCachingCanBeDisabled() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "vllm";
  config.distributed_backend = "mp";
  config.enable_prefix_caching = false;
  const auto args = naim::infer::VllmLaunchArgumentBuilder{}.Build(
      config, "/models/qwen", std::optional<std::string>("qwen"), false, false);
  Expect(std::find(args.begin(), args.end(), "--enable-prefix-caching") ==
             args.end(),
         "vLLM prefix caching flag must be omitted when disabled");
  // vLLM enables the cache by default; only the explicit flag disables it.
  Expect(std::count(args.begin(), args.end(), "--no-enable-prefix-caching") ==
             1,
         "vLLM prefix caching must be disabled explicitly");
  Expect(std::find(args.begin(), args.end(), "--prefix-match-unit") ==
             args.end(),
         "vLLM prefix match unit must be omitted by default");
  config.enable_prefix_caching = true;
  config.prefix_match_unit = 16;
  const auto tuned_args = naim::infer::VllmLaunchArgumentBuilder{}.Build(
      config, "/models/qwen", std::optional<std::string>("qwen"), false, false);
  const auto unit =
      std::find(tuned_args.begin(), tuned_args.end(), "--prefix-match-unit");
  Expect(unit != tuned_args.end() && std::next(unit) != tuned_args.end() &&
             *std::next(unit) == "16",
         "vLLM prefix match unit must reach the launch command");
  config.enable_prefix_caching = false;
  bool rejected_without_cache = false;
  try {
    static_cast<void>(naim::infer::VllmLaunchArgumentBuilder{}.Build(
        config, "/models/qwen", std::optional<std::string>("qwen"), false,
        false));
  } catch (const std::invalid_argument &) {
    rejected_without_cache = true;
  }
  Expect(rejected_without_cache,
         "vLLM prefix match unit must require prefix caching");
  std::cout << "ok: infer-vllm-prefix-caching-disabled\n";
}

void LlamaPromptCacheFollowsPrefixCaching() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "llama.cpp";
  nlohmann::json payload = {{"cache_prompt", true}};
  Expect(naim::infer::LlamaPromptCachePolicy{}.LaunchArgs(config).empty(),
         "llama.cpp keeps its prompt cache by default");
  naim::infer::LlamaPromptCachePolicy{}.ApplyToRequest(config, &payload);
  Expect(payload.at("cache_prompt") == true,
         "a plane with prefix caching keeps the cache choice of the request");

  config.enable_prefix_caching = false;
  const std::vector<std::string> expected = {"--no-cache-prompt", "--cache-ram", "0"};
  Expect(naim::infer::LlamaPromptCachePolicy{}.LaunchArgs(config) == expected,
         "llama-server must start without the prompt and host memory cache");
  naim::infer::LlamaPromptCachePolicy{}.ApplyToRequest(config, &payload);
  Expect(payload.at("cache_prompt") == false,
         "a request must not turn the prompt cache on again");

  config.runtime_engine = "vllm";
  nlohmann::json vllm_payload = nlohmann::json::object();
  naim::infer::LlamaPromptCachePolicy{}.ApplyToRequest(config, &vllm_payload);
  Expect(!vllm_payload.contains("cache_prompt"),
         "vLLM requests get no llama.cpp field");
  std::cout << "ok: infer-llama-prompt-cache-isolation\n";
}

void VllmTurboQuantModeFollowsKvCacheDtype() {
  Expect(naim::infer::IsVllmTurboQuantKvCacheDtype("turboquant_k8v4"),
         "vLLM TurboQuant K8V4 should enable the TurboQuant runtime path");
  Expect(!naim::infer::IsVllmTurboQuantKvCacheDtype("fp8"),
         "ordinary FP8 KV cache should disable the TurboQuant runtime path");
  Expect(!naim::infer::IsVllmTurboQuantKvCacheDtype("auto"),
         "automatic KV cache selection should disable the TurboQuant runtime "
         "path");
  std::cout << "ok: infer-vllm-turboquant-runtime-mode\n";
}

void VllmRuntimeHookPathIsAlwaysPrepended() {
  Expect(naim::infer::BuildVllmRuntimePythonPath("/runtime/hooks", "") ==
             "/runtime/hooks",
         "vLLM hook path should work without an existing Python path");
  Expect(naim::infer::BuildVllmRuntimePythonPath("/runtime/hooks",
                                                 "/operator/extensions") ==
             "/runtime/hooks:/operator/extensions",
         "vLLM hook path should preserve operator Python extensions");
  bool rejected_empty_hook_path = false;
  try {
    static_cast<void>(
        naim::infer::BuildVllmRuntimePythonPath("", "/operator/extensions"));
  } catch (const std::invalid_argument &) {
    rejected_empty_hook_path = true;
  }
  Expect(rejected_empty_hook_path, "vLLM hook path should not be empty");
  std::cout << "ok: infer-vllm-runtime-hook-path\n";
}

void VllmFlashInferWorkspaceUsesPersistentModelCache() {
  naim::infer::RuntimeConfig config;
  config.model_cache_dir = "/naim/shared/models/cache";
  Expect(naim::infer::ResolveVllmFlashInferWorkspaceBase(config) ==
             "/naim/shared/models/cache/flashinfer-workspace",
         "FlashInfer workspace should use the persistent model cache");

  config.model_cache_dir.clear();
  config.models_root = "/operator/models";
  Expect(naim::infer::ResolveVllmFlashInferWorkspaceBase(config) ==
             "/operator/models/cache/flashinfer-workspace",
         "FlashInfer workspace should follow the configured models root");
  std::cout << "ok: infer-vllm-flashinfer-workspace\n";
}

} // namespace

void UpstreamHealthWatchStopsAfterFailuresInARow() {
  naim::infer::UpstreamHealthWatch watch(3);
  Expect(!watch.Observe(false) && !watch.Observe(false),
         "two failures must not stop the runtime");
  Expect(!watch.Observe(true) && watch.failures() == 0,
         "a healthy check must reset the failures");
  Expect(!watch.Observe(false) && !watch.Observe(false) && watch.Observe(false),
         "three failures in a row must stop the runtime");
}

int infer_readiness_policy_tests() {
  LlamaReplicaDoesNotRequireReplicaTopology();
  LlamaGatewayRequiresReplicaTopology();
  LlamaReplicaTopologyFollowsLocalInference();
  LlamaGatewayTopologyUsesObservedHealth();
  LlamaGatewayLoadsOnlyFreshMatchingHealth();
  LocalRuntimeRequiresReplicaTopologyByDefault();
  VllmMpRuntimeDoesNotRequireNaimReplicaTopology();
  VllmLaunchArgumentsAreUnique();
  VllmPrefixCachingCanBeDisabled();
  LlamaPromptCacheFollowsPrefixCaching();
  VllmTurboQuantModeFollowsKvCacheDtype();
  VllmRuntimeHookPathIsAlwaysPrepended();
  VllmFlashInferWorkspaceUsesPersistentModelCache();
  UpstreamHealthWatchStopsAfterFailuresInARow();
  return 0;
}

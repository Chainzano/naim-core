#include "runtime/infer_readiness_policy.h"

#include <iostream>
#include <stdexcept>

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void LlamaRpcLeafDoesNotRequireReplicaTopology() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "llama.cpp";
  config.distributed_backend = "llama_rpc";

  Expect(
      !naim::infer::RuntimeStatusRequiresReplicaTopologyReady(
          config,
          "llama-rpc-head"),
      "llama-rpc leaf should not gate its own status on replica topology");
  std::cout << "ok: infer-readiness-llama-rpc-leaf\n";
}

void LlamaRpcGatewayRequiresReplicaTopology() {
  naim::infer::RuntimeConfig config;
  config.runtime_engine = "llama.cpp";
  config.distributed_backend = "llama_rpc";
  config.replica_upstreams.push_back("http://infer-a:18087");

  Expect(
      naim::infer::RuntimeStatusRequiresReplicaTopologyReady(
          config,
          "llama-rpc-gateway"),
      "llama-rpc gateway should gate status on replica topology");
  std::cout << "ok: infer-readiness-llama-rpc-gateway\n";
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
      "vLLM mp runtime should use gateway health rather than NAIM worker topology");
  std::cout << "ok: infer-readiness-vllm-mp\n";
}

}  // namespace

int infer_readiness_policy_tests() {
  LlamaRpcLeafDoesNotRequireReplicaTopology();
  LlamaRpcGatewayRequiresReplicaTopology();
  LocalRuntimeRequiresReplicaTopologyByDefault();
  VllmMpRuntimeDoesNotRequireNaimReplicaTopology();
  return 0;
}

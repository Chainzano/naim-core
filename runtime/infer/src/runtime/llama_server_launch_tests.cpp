#include "naim/runtime/infer/runtime/llama_server_launch.h"

#include <algorithm>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using naim::infer::BuildLlamaServerArgs;
using naim::infer::LlamaPrefillBatch;
using naim::infer::ResolveLlamaServerArgs;
using naim::infer::RuntimeConfig;
using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("llama server launch: " + message);
  }
}

bool HasFlag(const std::vector<std::string>& args, const std::string& flag) {
  return std::find(args.begin(), args.end(), flag) != args.end();
}

std::size_t CountFlag(const std::vector<std::string>& args, const std::string& flag) {
  return static_cast<std::size_t>(std::count(args.begin(), args.end(), flag));
}

std::optional<std::string> ValueOf(const std::vector<std::string>& args,
                                   const std::string& flag) {
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == flag) {
      return args[i + 1];
    }
  }
  return std::nullopt;
}

RuntimeConfig BaseConfig() {
  RuntimeConfig config;
  config.runtime_engine = "llama.cpp";
  config.runtime_flavor = "default";
  config.llama_port = 18099;
  config.llama_ctx_size = 32768;
  config.max_model_len = 0;
  config.max_num_seqs = 1;
  config.llama_threads = 4;
  config.llama_gpu_layers = 0;
  return config;
}

json ActiveModel(const std::string& model_id, const std::string& path) {
  return json{{"model_id", model_id},
              {"served_model_name", model_id},
              {"cached_runtime_model_path", path},
              {"runtime_profile", "generic"}};
}

void CheckGemmaAdaptation() {
  const auto args = BuildLlamaServerArgs(
      BaseConfig(), ActiveModel("gemma-4-31b-it", "/models/gemma-4-31b-it.gguf"),
      "/models/gemma-4-31b-it.gguf", false, LlamaPrefillBatch{4096, 2048});
  Expect(ValueOf(args, "--ctx-size") == std::optional<std::string>("32768"), "gemma ctx size");
  Expect(ValueOf(args, "--parallel") == std::optional<std::string>("1"), "gemma parallel");
  Expect(ValueOf(args, "--batch-size") == std::optional<std::string>("4096"), "gemma batch");
  Expect(ValueOf(args, "--ubatch-size") == std::optional<std::string>("2048"), "gemma ubatch");
  Expect(HasFlag(args, "--jinja"), "gemma jinja");
  Expect(ValueOf(args, "--chat-template-file") ==
             std::optional<std::string>("/runtime/infer/templates/google-gemma-4.jinja"),
         "gemma chat template file");
  Expect(ValueOf(args, "--reasoning-format") == std::optional<std::string>("none"),
         "gemma reasoning format");
  Expect(ValueOf(args, "--alias") == std::optional<std::string>("gemma-4-31b-it"), "gemma alias");
  Expect(HasFlag(args, "--cache-prompt"), "prefix caching on by default");
  Expect(HasFlag(args, "--no-cache-idle-slots"), "single slot: no idle slot cache");
  std::cout << "ok: gemma launch adaptation\n";
}

void CheckGemma3UsesEmbeddedTemplate() {
  // Gemma 3 is not the Gemma 4 family: no --jinja or chat template file, the
  // template lives in the GGUF. This is the model the prefill benchmark uses.
  const auto args = BuildLlamaServerArgs(
      BaseConfig(), ActiveModel("gemma-3-270m-it", "/models/gemma-3-270m-it.gguf"),
      "/models/gemma-3-270m-it.gguf", false, LlamaPrefillBatch{4096, 2048});
  Expect(!HasFlag(args, "--jinja"), "gemma 3 gets no jinja flag");
  Expect(!HasFlag(args, "--chat-template-file"), "gemma 3 gets no chat template file");
  Expect(HasFlag(args, "--moe-cache-fit"), "gemma 3 gets moe cache fit");
  std::cout << "ok: gemma 3 launch adaptation\n";
}

void CheckGenericAndQwen4() {
  const auto generic = BuildLlamaServerArgs(BaseConfig(),
                                            ActiveModel("some-dense-7b", "/models/dense.gguf"),
                                            "/models/dense.gguf", false, LlamaPrefillBatch{2048, 1024});
  Expect(!HasFlag(generic, "--chat-template-file"), "generic gets no chat template");
  Expect(HasFlag(generic, "--moe-cache-fit"), "generic gets moe cache fit");
  Expect(ValueOf(generic, "--ubatch-size") == std::optional<std::string>("1024"), "generic ubatch");

  const auto qwen4 = BuildLlamaServerArgs(BaseConfig(),
                                           ActiveModel("qwen4-35b", "/models/qwen4.gguf"),
                                           "/models/qwen4.gguf", false, LlamaPrefillBatch{2048, 1024});
  Expect(HasFlag(qwen4, "--jinja"), "qwen4 jinja");
  Expect(ValueOf(qwen4, "--lazy-mode") == std::optional<std::string>("on"), "qwen4 lazy mode");
  Expect(!HasFlag(qwen4, "--override-tensor"), "qwen4 with moe cache fit needs no tensor override");

  const auto qwen4_turbo = BuildLlamaServerArgs(BaseConfig(),
                                                 ActiveModel("qwen4-35b", "/models/qwen4.gguf"),
                                                 "/models/qwen4.gguf", true,
                                                 LlamaPrefillBatch{2048, 1024});
  Expect(ValueOf(qwen4_turbo, "--override-tensor") ==
             std::optional<std::string>("per_layer_token_embd=CPU"),
         "turboquant qwen4 keeps the tensor override");
  Expect(!HasFlag(qwen4_turbo, "--moe-cache-fit"), "turboquant fork has no moe cache fit");
  std::cout << "ok: generic and qwen4 launch adaptation\n";
}

void CheckTierWinsOverSavedArgs() {
  json active = ActiveModel("gemma-3-270m-it", "/models/gemma.gguf");
  active["llama_args"] = json::array({"--batch-size", "512", "--ubatch-size", "256"});
  const auto args = BuildLlamaServerArgs(BaseConfig(), active, "/models/gemma.gguf", false,
                                         LlamaPrefillBatch{2048, 1024});
  Expect(CountFlag(args, "--batch-size") == 1 && ValueOf(args, "--batch-size") == std::optional<std::string>("2048"),
         "tier replaces a saved batch size");
  Expect(CountFlag(args, "--ubatch-size") == 1 && ValueOf(args, "--ubatch-size") == std::optional<std::string>("1024"),
         "tier replaces a saved ubatch size");
  std::cout << "ok: prefill tier wins over saved llama_args\n";
}

void CheckResolveTiers() {
  int validations = 0;
  const auto args = ResolveLlamaServerArgs(
      BaseConfig(), ActiveModel("gemma-3-270m-it", "/models/gemma.gguf"),
      "/models/gemma.gguf", false,
      [&validations](const json&, const std::filesystem::path&,
                     const std::vector<std::string>&) { ++validations; });
  const auto batch = ValueOf(args, "--batch-size");
  const auto ubatch = ValueOf(args, "--ubatch-size");
  Expect(batch.has_value() && ubatch.has_value(), "resolved args carry a prefill batch");
  Expect(CountFlag(args, "--batch-size") == 1 && CountFlag(args, "--ubatch-size") == 1,
         "resolved args carry exactly one batch pair");
  const int batch_value = std::stoi(*batch);
  const int ubatch_value = std::stoi(*ubatch);
  Expect(batch_value == 4096 || batch_value == 2048, "resolved batch is a known tier");
  Expect(ubatch_value <= batch_value, "ubatch never exceeds batch");
  Expect(validations >= 1, "validator runs on the built command");
  std::cout << "ok: resolve tiers picks a prefill batch (batch " << batch_value << ", ubatch "
            << ubatch_value << ")\n";
}

}  // namespace

int llama_server_launch_tests() {
  CheckGemmaAdaptation();
  CheckGemma3UsesEmbeddedTemplate();
  CheckGenericAndQwen4();
  CheckTierWinsOverSavedArgs();
  CheckResolveTiers();
  return 0;
}

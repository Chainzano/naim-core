#include "naim/runtime/model_adapter.h"

#include <algorithm>
#include <stdexcept>

using naim::runtime::ModelAdapter;
using naim::runtime::ModelFamily;
using naim::runtime::ModelIdentity;
using nlohmann::json;

namespace {

void Expect(bool condition, const char* message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

ModelIdentity Id(std::string model_id = {}, std::string served_model_name = {}) {
  ModelIdentity identity;
  identity.model_id = std::move(model_id);
  identity.served_model_name = std::move(served_model_name);
  return identity;
}

void TestPlaneContextWins() {
  const auto identity = ModelAdapter::IdentityFromActiveModelJson(json{
      {"llama_args", {"--jinja", "--ctx-size", "16384", "-c", "8192",
                      "--ctx-size=4096", "-c=2048", "--cache-type-k", "f16"}}});
  std::vector<std::string> args{"--ctx-size", "131072", "--parallel", "4"};
  ModelAdapter::AdaptLaunchArgs(&args, identity);
  const std::vector<std::string> expected{
      "--ctx-size", "131072", "--parallel", "4", "--jinja", "--cache-type-k", "f16",
      "--moe-cache-fit"};
  Expect(args == expected, "saved model flags must preserve the plane context");
}

void TestRemovedCacheTypesInSavedArgs() {
  for (const auto& saved : {std::vector<std::string>{"--cache-type-k", "turbo3"},
                            std::vector<std::string>{"-ctv=turbo4"},
                            std::vector<std::string>{"--cache-type-v-draft", "turbo4"}}) {
    const auto identity = ModelAdapter::IdentityFromActiveModelJson(json{{"llama_args", saved}});
    std::vector<std::string> args{"--ctx-size", "4096"};
    bool rejected = false;
    try {
      ModelAdapter::AdaptLaunchArgs(&args, identity);
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    Expect(rejected, "removed KV cache types must be rejected before launch");
    Expect(args == std::vector<std::string>{"--ctx-size", "4096"},
           "invalid saved args must not modify the launch arguments");
  }
}

void TestFamilyDetection() {
  Expect(
      ModelAdapter::DetectFamily(Id("google/gemma-4-31B-it")) == ModelFamily::Gemma4,
      "expected gemma family");
  Expect(
      ModelAdapter::DetectFamily(Id({}, "qwen-35b-chat")) == ModelFamily::QwenLegacyChat,
      "expected qwen family");
  Expect(
      ModelAdapter::DetectFamily(Id("meta/llama-3")) == ModelFamily::Generic,
      "expected generic family");
}

void TestGemmaLaunchArgs() {
  std::vector<std::string> args = {"--ctx-size", "4096"};
  ModelIdentity identity = Id("google/gemma-4-31B-it");
  identity.llama_args = {"--threads", "8"};
  ModelAdapter::AdaptLaunchArgs(
      &args, identity);
  Expect(
      std::find(args.begin(), args.end(), "--jinja") != args.end(),
      "expected gemma jinja flag");
  Expect(
      std::find(args.begin(), args.end(), "--reasoning-format") != args.end(),
      "expected gemma reasoning-format");
  Expect(
      std::find(args.begin(), args.end(), "--threads") != args.end(),
      "expected active-model llama args");
  Expect(
      std::count(args.begin(), args.end(), "--moe-cache-fit") == 1,
      "expected gemma to use the MoE cache fitter");
}

void TestQwen4LaunchArgs() {
  const auto count = [](const std::vector<std::string>& args, const std::string& value) {
    return std::count(args.begin(), args.end(), value);
  };
  std::vector<std::string> args = {"--ctx-size", "32768"};
  ModelIdentity identity = Id("orcarouter/Qwen4-35B-A3B-abliterated-GGUF");
  identity.llama_args = {"--reasoning", "off"};
  ModelAdapter::AdaptLaunchArgs(&args, identity);
  const std::vector<std::string> expected = {
      "--ctx-size", "32768", "--reasoning", "off", "--jinja", "--lazy-mode", "on",
      "--moe-cache-fit"};
  Expect(args == expected, "expected qwen4 launch args after the active-model args");

  std::vector<std::string> own = {"-ot", "blk.0=CPU", "--lazy-mode", "off", "--no-jinja"};
  ModelAdapter::AdaptLaunchArgs(&own, Id({}, "Qwen4-35B-A3B"));
  Expect(own.size() == 6 && count(own, "--override-tensor") == 0 &&
             count(own, "--jinja") == 0 && count(own, "on") == 0 &&
             count(own, "--moe-cache-fit") == 1,
         "qwen4 launch args must not replace operator args");

  std::vector<std::string> qwen3 = {"--ctx-size", "4096"};
  ModelAdapter::AdaptLaunchArgs(&qwen3, Id("orcarouter/Qwen3.8-27B-Uncensored-FP8"));
  Expect(qwen3 == std::vector<std::string>({"--ctx-size", "4096", "--moe-cache-fit"}),
         "qwen3 launch args only gain the MoE cache fitter");
}

void TestMoeCacheFitLaunchArgs() {
  const auto count = [](const std::vector<std::string>& args, const std::string& value) {
    return std::count(args.begin(), args.end(), value);
  };
  for (const auto* model : {"generic-model", "Qwen4-35B-A3B", "gemma-4", "Muse-Glimmer"}) {
    std::vector<std::string> args = {"--ctx-size", "4096"};
    ModelAdapter::AdaptLaunchArgs(&args, Id(model));
    ModelAdapter::AdaptLaunchArgs(&args, Id(model));
    Expect(count(args, "--moe-cache-fit") == 1,
           "every model family must get --moe-cache-fit exactly once");
  }

  std::vector<std::string> explicit_fit = {
      "--moe-cache-fit", "--threads", "4", "--load-mode", "none"};
  ModelAdapter::AdaptLaunchArgs(&explicit_fit, Id("generic-model"));
  Expect(count(explicit_fit, "--moe-cache-fit") == 1 &&
             count(explicit_fit, "--threads") == 1 &&
             count(explicit_fit, "--load-mode") == 1,
         "an existing MoE cache fit flag and operator settings must be preserved");
}

void TestInteractionPayloadAdaptation() {
  for (const auto* model : {"Qwen/Qwen3.6-35B-A3B", "gemma-4", "generic-model"}) {
    for (const bool thinking_enabled : {false, true}) {
      json payload = {
          {"messages", json::array({json{{"role", "user"}, {"content", "Hello"}}})},
          {"chat_template_kwargs", {{"enable_thinking", !thinking_enabled},
                                     {"thinking", !thinking_enabled}}},
          {"chat_template", "client template"},
          {"thinking_enabled", !thinking_enabled},
          {"reasoning_effort", thinking_enabled ? "none" : "high"},
          {"temperature", 0.7},
      };
      ModelAdapter::AdaptInteractionPayload(
          &payload, Id(model), naim::runtime::ModelAdapterPolicy{thinking_enabled});
      Expect(payload.at("chat_template_kwargs") ==
                 json{{"enable_thinking", thinking_enabled}},
             "all model families must use the operator thinking setting");
      Expect(!payload.contains("chat_template") &&
                 !payload.contains("thinking_enabled") &&
                 !payload.contains("reasoning_effort"),
             "client template and reasoning controls must be removed");
      Expect(payload.at("temperature") == 0.7 && payload.at("messages").size() == 1,
             "unrelated request settings must remain intact");
    }
  }
  for (const bool thinking_enabled : {false, true}) {
    json payload = {
        {"messages", json::array({json{{"role", "user"}, {"content", "Hello"}}})},
        {"chat_template_kwargs", {{"reasoning_effort", thinking_enabled ? "none" : "high"}}},
    };
    ModelAdapter::AdaptInteractionPayload(
        &payload, Id("OpenUncensored/Inkling-2-Mini-Uncensored"),
        naim::runtime::ModelAdapterPolicy{thinking_enabled, true});
    Expect(payload.at("chat_template_kwargs") ==
               json{{"enable_thinking", thinking_enabled},
                    {"reasoning_effort", thinking_enabled ? "high" : "none"}},
           "a reasoning-effort model must get the operator thinking setting as effort");
  }
}

void TestMuseGlimmer() {
  const auto model = Id("AtomicChat/Muse-Glimmer-1.5-30B-Uncensored-GGUF");
  auto alias = Id("maglev");
  alias.cached_runtime_model_path = "/models/MUSE_GLIMMER-1.5.gguf";
  Expect(ModelAdapter::DetectFamily(model) == ModelFamily::MuseGlimmer &&
             ModelAdapter::DetectFamily(alias) == ModelFamily::MuseGlimmer &&
             ModelAdapter::DetectFamily(Id("", "MuseGlimmer")) == ModelFamily::MuseGlimmer &&
             ModelAdapter::DetectFamily(Id("museum")) == ModelFamily::Generic,
         "Muse Glimmer identity detection");
  std::vector<std::string> args;
  ModelAdapter::AdaptLaunchArgs(&args, model);
  ModelAdapter::AdaptLaunchArgs(&args, model);
  Expect(args == std::vector<std::string>({"--jinja", "--moe-cache-fit"}),
         "Muse needs one Jinja flag");
  args = {"--no-jinja"};
  ModelAdapter::AdaptLaunchArgs(&args, model);
  Expect(args == std::vector<std::string>({"--no-jinja", "--moe-cache-fit"}),
         "respect explicit launch arguments");
}

void TestPromptBuilder() {
  const json payload = {
      {"messages",
       json::array({
           json{{"role", "system"}, {"content", "You are helpful"}},
           json{{"role", "user"}, {"content", "Hello"}},
       })},
  };
  const std::string qwen_prompt = ModelAdapter::BuildLegacyChatPrompt(
      payload, Id("qwen3"));
  Expect(qwen_prompt.contains("<|im_start|>assistant"), "expected qwen prompt");
  const std::string generic_prompt = ModelAdapter::BuildLegacyChatPrompt(
      payload, Id("llama3"));
  Expect(generic_prompt.contains("assistant: "), "expected generic prompt");
}

void TestSanitizers() {
  const std::string gemma = ModelAdapter::SanitizeVisibleText(
      "<|channel>thought<channel|><think>secret</think>assistant: tuned<|im_end|>",
      Id("gemma-4"));
  Expect(gemma == "tuned", "expected gemma visible text sanitation");

  json payload = {
      {"choices",
       json::array({json{
           {"message",
            json{{"role", "assistant"},
                 {"content", "<|channel>thought<channel|>ready"},
                 {"reasoning_content", "hidden"}}},
           {"reasoning_content", "hidden"},
       }})},
  };
  ModelAdapter::SanitizeChatCompletionPayload(
      &payload, Id("gemma-4"));
  Expect(
      payload["choices"][0]["message"]["content"].get<std::string>() == "ready",
      "expected chat payload sanitation");
  Expect(
      !payload["choices"][0]["message"].contains("reasoning_content") &&
          !payload["choices"][0].contains("reasoning_content"),
      "expected reasoning_content removal");

  // Newer vLLM names the field reasoning. It is removed by default and kept
  // as reasoning_content only for a requested trace.
  const json newer = {
      {"choices",
       json::array({json{{"message", json{{"role", "assistant"},
                                          {"content", "ready"},
                                          {"reasoning", "steps"}}}}})}};
  auto stripped = newer;
  ModelAdapter::SanitizeChatCompletionPayload(&stripped, Id("inkling"));
  Expect(!stripped["choices"][0]["message"].contains("reasoning") &&
             !stripped["choices"][0]["message"].contains("reasoning_content"),
         "expected reasoning removal");
  auto kept = newer;
  ModelAdapter::SanitizeChatCompletionPayload(&kept, Id("inkling"), true);
  Expect(kept["choices"][0]["message"].value("reasoning_content", "") ==
                 "steps" &&
             !kept["choices"][0]["message"].contains("reasoning") &&
             kept["choices"][0]["message"].value("content", "") == "ready",
         "expected normalized reasoning_content for a requested trace");
}

void TestSpeculativeLaunchArgs() {
  std::vector<std::string> args = {"--parallel", "4"};
  ModelAdapter::AppendSpeculativeLaunchArgs(&args, json::object());
  Expect(args.size() == 2, "expected no speculative args without a config");

  ModelAdapter::AppendSpeculativeLaunchArgs(
      &args, json{{"method", "mtp"}, {"num_speculative_tokens", 2}});
  const std::vector<std::string> expected = {
      "--parallel", "4", "--spec-type", "draft-mtp", "--spec-draft-n-max", "2"};
  Expect(args == expected, "expected llama-server MTP draft args");

  args.clear();
  ModelAdapter::AppendSpeculativeLaunchArgs(
      &args, json{{"method", "dflash2"}, {"draft_file", "db.gguf"}, {"num_speculative_tokens", 7}});
  Expect(args == std::vector<std::string>({"-md", "/naim/shared/drafts/db.gguf", "-ngld", "99",
                                          "--spec-type", "draft-dflash2", "--spec-draft-n-max", "7"}),
         "expected DFlash2 sidecar and depth");

  for (const json& invalid : {json{{"method", "eagle"}, {"num_speculative_tokens", 2}},
                              json{{"method", "mtp"}, {"num_speculative_tokens", 0}}}) {
    bool rejected = false;
    try {
      ModelAdapter::AppendSpeculativeLaunchArgs(&args, invalid);
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    Expect(rejected, "expected an unsupported speculative config to be rejected");
  }
}

}  // namespace

int model_adapter_tests() {
  TestFamilyDetection();
  TestPlaneContextWins();
  TestRemovedCacheTypesInSavedArgs();
  TestGemmaLaunchArgs();
  TestQwen4LaunchArgs();
  TestMoeCacheFitLaunchArgs();
  TestSpeculativeLaunchArgs();
  TestInteractionPayloadAdaptation();
  TestMuseGlimmer();
  TestPromptBuilder();
  TestSanitizers();
  return 0;
}

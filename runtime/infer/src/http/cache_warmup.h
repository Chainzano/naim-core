#pragma once

#include <algorithm>
#include <cstddef>
#include <iterator>
#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/runtime/infer/http/infer_http_types.h"
#include "naim/runtime/infer/runtime/replica_affinity_router.h"

namespace naim::infer {

// The reserved schema opts into a cache-only operation. The final user
// message and optional assistant prefill belong to the review, not its prefix.
inline std::optional<std::size_t> CacheWarmupReviewIndex(
    const nlohmann::ordered_json& request) {
  using Json = nlohmann::ordered_json;
  if (!request.is_object() ||
      !request.contains(Json::json_pointer("/response_format/json_schema/name")) ||
      request.at(Json::json_pointer("/response_format/json_schema/name")) !=
          "naim_cache_warmup_v1" ||
      !request.contains(Json::json_pointer("/response_format/type")) ||
      request.at(Json::json_pointer("/response_format/type")) != "json_schema") {
    return std::nullopt;
  }

  const auto messages = request.find("messages");
  if (messages == request.end() || !messages->is_array() || messages->size() < 2 ||
      (request.contains("stream") && !request.at("stream").is_boolean()) ||
      (request.contains("model") && !request.at("model").is_string()) ||
      (request.contains("cache_prompt") && request.at("cache_prompt") != true)) {
    return std::nullopt;
  }

  const auto has_role = [](const Json& message, const char* role) {
    return message.is_object() && message.contains("role") && message.at("role") == role;
  };
  auto review = std::prev(messages->end());
  const bool has_prefill = has_role(*review, "assistant");
  if (has_prefill) --review;
  if (review == messages->begin() || !has_role(*review, "user")) return std::nullopt;

  return static_cast<std::size_t>(std::distance(messages->begin(), review));
}

inline std::optional<nlohmann::ordered_json> CacheWarmupPrefix(
    const nlohmann::ordered_json& request) {
  const auto index = CacheWarmupReviewIndex(request);
  if (!index) return std::nullopt;
  auto prefix = request;
  auto& messages = prefix.at("messages");
  messages.erase(messages.begin() + static_cast<std::ptrdiff_t>(*index), messages.end());
  return prefix;
}

// A cold cache warmup asks the worker to prefill and run exactly one token.
// The worker must verify the signed scope before the gateway acknowledges it.
inline bool WantsPreparedWarmup(const nlohmann::ordered_json& request) {
  if (!CacheWarmupReviewIndex(request) || request.value("stream", false)) return false;
  bool has_limit = false;
  for (const char* key : {"max_tokens", "max_completion_tokens"}) {
    const auto value = request.find(key);
    if (value == request.end()) continue;
    if (!value->is_number_integer() || *value != 1) return false;
    has_limit = true;
  }
  for (const char* key : {"__naim_kv_scope", "__naim_kv_proof"}) {
    const auto value = request.find(key);
    if (value == request.end() || !value->is_string() ||
        value->get_ref<const std::string&>().size() != 64) {
      return false;
    }
  }
  return has_limit;
}

template <typename VerifyOwner>
void AcknowledgePreparedWarmup(int status, nlohmann::json& reply, VerifyOwner verify_owner) {
  if (status != 200 || !reply.is_object() || reply.contains("error")) return;
  const auto choices = reply.find("choices");
  const auto timings = reply.find("timings");
  const auto usage = reply.find("usage");
  if (choices == reply.end() || !choices->is_array() || choices->size() != 1 ||
      timings == reply.end() || !timings->is_object() ||
      usage == reply.end() || !usage->is_object()) {
    return;
  }

  auto& choice = choices->front();
  if (!choice.is_object() || choice.contains("error") ||
      !choice.contains("finish_reason") || choice.at("finish_reason") != "length") {
    return;
  }
  auto message = choice.find("message");
  if (message == choice.end() || !message->is_object() || message->contains("error") ||
      !message->contains("role") || message->at("role") != "assistant") {
    return;
  }

  const auto one_token = [](const nlohmann::json& object, const char* key) {
    const auto value = object.find(key);
    return value != object.end() && value->is_number_integer() && *value == 1;
  };
  const auto prompt = timings->find("prompt_n");
  const auto prompt_ms = timings->find("prompt_ms");
  if (prompt == timings->end() || !prompt->is_number_integer() || *prompt <= 0 ||
      prompt_ms == timings->end() || !prompt_ms->is_number() || *prompt_ms < 0 ||
      !one_token(*timings, "predicted_n") || !one_token(*usage, "completion_tokens") ||
      !verify_owner()) {
    return;
  }

  (*message)["content"] = R"({"cache":"prepared"})";
  choice["finish_reason"] = "stop";
}

inline SimpleResponse CacheWarmupResponse(const nlohmann::ordered_json& request) {
  using Json = nlohmann::ordered_json;
  const bool stream = request.value("stream", false);
  const Json message{{"role", "assistant"}, {"content", R"({"cache":"resident"})"}};
  const Json choice{{"index", 0}, {stream ? "delta" : "message", message},
                    {"finish_reason", "stop"}};
  const Json ack{{"object", stream ? "chat.completion.chunk" : "chat.completion"},
                 {"model", request.value("model", "")}, {"choices", Json::array({choice})},
                 {"usage", {{"prompt_tokens", 0}, {"completion_tokens", 0}, {"total_tokens", 0}}}};
  if (stream) {
    return {200, "text/event-stream", "data: " + ack.dump() + "\n\ndata: [DONE]\n\n"};
  }
  return {200, "application/json", ack.dump()};
}

// Use only the selected free slot from a live, authenticated worker probe.
inline std::optional<SimpleResponse> ResidentWarmup(
    const ReplicaAffinityRouter& router, const ReplicaAffinityRouter::SlotStates& live,
    const std::string& body) {
  if (live.empty() || body.find("naim_cache_warmup_v1") == std::string::npos) {
    return std::nullopt;
  }
  const auto request = nlohmann::ordered_json::parse(body, nullptr, false);
  const auto prefix = CacheWarmupPrefix(request);
  if (!prefix) return std::nullopt;

  const auto required = router.PrefixHashes(prefix->dump()).size();
  if (required == 0 || std::none_of(live.begin(), live.end(), [required](const auto& entry) {
        return entry.second.available > 0 && entry.second.matched >= required;
      })) {
    return std::nullopt;
  }
  return CacheWarmupResponse(request);
}

}  // namespace naim::infer

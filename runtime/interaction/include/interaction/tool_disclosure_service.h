#pragma once

#include <optional>

#include <nlohmann/json.hpp>

namespace naim::interaction_runtime {

// Keeps client tools inside one request. Only the client may execute a selected tool.
class ToolDisclosureService final {
 public:
  ToolDisclosureService(nlohmann::json request, bool enabled, int minimum_schema_bytes);

  bool active() const;
  const nlohmann::json& initial_request() const;
  std::optional<nlohmann::json> ContinueAfter(const nlohmann::json& response) const;
  bool IsInternalCall(const nlohmann::json& response) const;
  const nlohmann::json& original_request() const;

 private:
  nlohmann::json original_;
  nlohmann::json initial_;
  bool active_ = false;
};

}  // namespace naim::interaction_runtime

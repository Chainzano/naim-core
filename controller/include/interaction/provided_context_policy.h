#pragma once

#include <set>
#include <string>
#include <nlohmann/json_fwd.hpp>

namespace naim::controller {

class ProvidedContextPolicy final {
 public:
  bool IsProvidedOnly(const nlohmann::json& payload) const;
  void Validate(const nlohmann::json& payload) const;
  nlohmann::json UpstreamFields(const nlohmann::json& payload) const;

 private:
  static const std::set<std::string>& Fields();
};

}  // namespace naim::controller

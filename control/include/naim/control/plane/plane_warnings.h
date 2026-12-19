#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/models.h"

namespace naim::controller {

// What an operator must know before the save of a plane. A warning does not
// refuse the save.
class PlaneWarnings final {
 public:
  // A list of {code, message, removes_data}. `stored` is empty for a new
  // plane. `next_v2` is `next` in the format of desired state v2.
  static nlohmann::json Of(const std::optional<naim::DesiredState>& stored,
                           const naim::DesiredState& next, const nlohmann::json& next_v2);

 private:
  // The services with stored data that the new state does not have.
  static void AddRemovedData(nlohmann::json* warnings, const naim::DesiredState& stored,
                             const naim::DesiredState& next);
  static void AddRuntimeAdvice(nlohmann::json* warnings, const nlohmann::json& next_v2);
  static void AddApplicationAdvice(nlohmann::json* warnings, const nlohmann::json& next_v2);
  static void Add(nlohmann::json* warnings, const std::string& code, const std::string& message,
                  bool removes_data = false);
};

}  // namespace naim::controller

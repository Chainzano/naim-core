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
  // A list of {code, message, detaches_data}. `stored` is empty for a new
  // plane. `next_v2` is `next` in the format of desired state v2.
  static nlohmann::json Of(const std::optional<naim::DesiredState>& stored,
                           const naim::DesiredState& next, const nlohmann::json& next_v2);

 private:
  // The services that lose their stored data: the new state does not have them,
  // or they move. A node keeps the disk of a service that went away, but
  // nothing moves its data to another node.
  static void AddDetachedData(nlohmann::json* warnings, const naim::DesiredState& stored,
                             const naim::DesiredState& next);
  // Empty if the disk has no data that is worth a warning.
  static std::string DataOwner(const naim::DesiredState& state, const naim::DiskSpec& disk);
  static void AddRuntimeAdvice(nlohmann::json* warnings, const nlohmann::json& next_v2);
  static void AddApplicationAdvice(nlohmann::json* warnings, const nlohmann::json& next_v2);
  static void Add(nlohmann::json* warnings, const std::string& code, const std::string& message,
                  bool detaches_data = false);
};

}  // namespace naim::controller

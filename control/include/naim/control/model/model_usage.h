#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Tells what uses the files of a model.
class ModelUsage final {
 public:
  explicit ModelUsage(const naim::ControllerStore& store);

  // The model paths of the planes. A value has the plane, or plane:instance.
  std::map<std::string, std::vector<std::string>> PlanesByPath() const;
  // The planes that use one of the paths or a file in them.
  std::vector<std::string> Planes(const std::vector<std::string>& paths) const;
  // The id of an unfinished training job that uses one of the paths.
  std::optional<std::string> TrainingJob(const std::vector<std::string>& paths) const;

 private:
  static bool Names(const nlohmann::json& value, const std::vector<std::string>& paths,
                    int depth = 0);

  const naim::ControllerStore& store_;
};

}  // namespace naim::controller

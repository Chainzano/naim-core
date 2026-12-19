#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

namespace naim::controller {

// Queues the update of each connected node, and of each Knowledge Vault on a
// connected node, to the images of a release.
class ManagedReleaseRollout final {
 public:
  explicit ManagedReleaseRollout(std::string db_path);

  static nlohmann::json LoadManifest(const std::string& path);

  // Throws std::invalid_argument for a manifest without its required fields.
  static void CheckManifest(const nlohmann::json& manifest);

  // Checks the manifest first; a wrong manifest queues nothing.
  // source: where the manifest came from, for the assignments.
  nlohmann::json Start(const nlohmann::json& manifest,
                       const std::string& source,
                       const std::optional<std::string>& status_message) const;

 private:
  static nlohmann::json ParseObject(const std::string& text);

  std::string db_path_;
};

}  // namespace naim::controller

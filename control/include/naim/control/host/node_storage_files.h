#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Which node can send files of its storage to another node.
class NodeStorageFiles final {
 public:
  explicit NodeStorageFiles(naim::ControllerStore& store);

  // The node that has the model file `path`: `node_name`, or if it is empty, the
  // node of the download job or the first node whose storage has the path.
  std::optional<std::string> FindModelSource(const std::string& node_name,
                                             const std::string& path) const;

  static int RequesterAssignment(const nlohmann::json& body);

  // Empty if the active assignment does not cover every requested path.
  std::string ReadScope(const std::string& requester, int assignment_id,
                        const std::string& source, const std::vector<std::string>& paths,
                        int* cache_seconds = nullptr) const;

  // A connected node with the role storage or compute.
  static bool CanSend(const naim::RegisteredHostRecord& host);
  // The same, and `path` is in the storage folder of the node.
  static bool CanSend(const naim::RegisteredHostRecord& host, const std::string& path);
  static std::string StorageRoot(const naim::RegisteredHostRecord& host);
  static std::string NormalPath(const std::filesystem::path& path);

 private:
  static bool IsAbsoluteHostPath(const std::string& path);
  static bool IsInside(const std::filesystem::path& path, const std::filesystem::path& root);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller

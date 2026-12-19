#pragma once

#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Model files that go between nodes without a direct link: a node asks for a
// list of files or for a part of a file, and the node that has them gets an
// assignment. `node_name` is the node that asks. An Ok result can be a
// refusal: its payload has the status, for example "not_found".
class ModelFileRequests final {
 public:
  explicit ModelFileRequests(naim::ControllerStore& store);

  ServiceResult RequestChunk(const std::string& node_name, const nlohmann::json& body) const;
  ServiceResult ReadChunk(const std::string& node_name, const nlohmann::json& body) const;
  ServiceResult RequestManifest(const std::string& node_name, const nlohmann::json& body) const;
  ServiceResult ReadManifest(const std::string& node_name, const nlohmann::json& body) const;

 private:
  // The texts of the two kinds of assignments.
  struct Kind {
    const char* assignment_type;
    const char* plane_prefix;
    const char* queued_message;
    const char* title;
    const char* detail;
    const char* queue_failed;
    const char* not_found;
    const char* other_requester;
  };
  static const Kind kChunk;
  static const Kind kManifest;

  // `work` is the payload of the assignment and a part of the answer.
  ServiceResult Enqueue(const Kind& kind, const std::string& node_name,
                        const std::string& source_node, const std::string& path,
                        const nlohmann::json& work) const;
  ServiceResult Read(const Kind& kind, const std::string& node_name,
                     const nlohmann::json& body) const;
  static bool IsForOtherNode(const std::string& node_name, const nlohmann::json& body);
  static std::vector<std::string> ReadSourcePaths(const nlohmann::json& body);
  static ServiceResult OtherNode();
  static ServiceResult Answer(const std::string& status, const std::string& message);

  naim::ControllerStore& store_;
};

}  // namespace naim::controller

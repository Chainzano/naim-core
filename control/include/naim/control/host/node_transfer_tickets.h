#pragma once

#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

// Tickets for a transfer between two nodes over a direct link: files or a NAIM
// release image of another node, or a file that goes to another node. The node
// that has the ticket shows it to the other node, and that node checks it here.
//
// `node_name` is the node that asks. An Ok result can be a refusal: its payload
// has the status, for example "not_available" or "expired".
class NodeTransferTickets final {
 public:
  NodeTransferTickets(std::string db_path, naim::ControllerStore& store);

  ServiceResult IssueFiles(const std::string& node_name, const nlohmann::json& body) const;
  ServiceResult IssueImage(const std::string& node_name, const nlohmann::json& body) const;
  // Checks a ticket of IssueFiles or IssueImage for the node that sends.
  ServiceResult CheckDownload(const std::string& node_name, const nlohmann::json& body) const;
  ServiceResult IssueUpload(const std::string& node_name, const nlohmann::json& body) const;
  // Checks a ticket of IssueUpload for the node that receives.
  ServiceResult CheckUpload(const std::string& node_name, const nlohmann::json& body) const;

 private:
  // The absolute paths of a request for files, or the refusal.
  struct SourcePaths {
    std::vector<std::string> paths;
    std::string refusal;
  };
  static SourcePaths ReadSourcePaths(const naim::RegisteredHostRecord& source,
                                     const nlohmann::json& requested);
  static bool IsNormalPath(const std::string& path);
  // A path below the storage folder.
  static bool IsSafeRelativePath(const std::string& path);
  static bool IsValidUpload(const naim::FileUploadTicketRecord& ticket);
  static bool IsValid(const std::string& expires_at);
  static ServiceResult BadRequest(const std::string& message);
  static ServiceResult Answer(const std::string& status, const std::string& message);

  std::string db_path_;
  naim::ControllerStore& store_;
};

}  // namespace naim::controller

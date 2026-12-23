#pragma once

#include <vector>

#include <optional>
#include <string>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/control/knowledge/knowledge_vault_service.h"

namespace naim::controller {

class KnowledgeVaultServiceRepository final {
 public:
  struct UnregisterConfirmation {
    std::string node_name;
    std::string updated_at;
  };

  ServiceResult UnregisterExternalService(
      const std::string& db_path,
      const std::string& service_id,
      const std::string& assignment_plane,
      const std::optional<UnregisterConfirmation>& confirmation) const;
  std::optional<KnowledgeVaultServiceRecord> LoadService(
      const std::string& db_path,
      const std::string& service_id) const;
  std::vector<KnowledgeVaultServiceRecord> LoadServices(
      const std::string& db_path) const;
  void UpsertService(
      const std::string& db_path,
      const KnowledgeVaultServiceRecord& record) const;
  bool UpdateServiceStatus(
      const std::string& db_path,
      const std::string& service_id,
      const nlohmann::json& status,
      int expected_placement_generation = -1) const;
  bool MarkServiceUnavailable(
      const std::string& db_path,
      const std::string& service_id,
      const std::string& message,
      int expected_placement_generation) const;
  void UpsertCandidate(
      const std::string& db_path,
      const std::string& service_id,
      const std::string& node_name,
      const nlohmann::json& status) const;
  std::vector<nlohmann::json> LoadCandidates(
      const std::string& db_path,
      const std::string& service_id) const;

 private:
  static std::string ToText(sqlite3_stmt* statement, int column);
  static void EnsureControllerSchema(const std::string& db_path);
};

}  // namespace naim::controller

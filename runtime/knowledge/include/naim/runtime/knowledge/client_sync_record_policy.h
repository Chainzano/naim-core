#pragma once

#include <set>
#include <string>
#include <nlohmann/json_fwd.hpp>

namespace naim::knowledge_runtime {

class ClientSyncRecordPolicy final {
 public:
  bool IsDeleted(const nlohmann::json& value) const;
  void ValidateFields(const nlohmann::json& value, const std::set<std::string>& allowed) const;
  bool HasPrivateMarker(const nlohmann::json& record) const;
  nlohmann::json ClientMetadata(nlohmann::json record) const;
};

}  // namespace naim::knowledge_runtime

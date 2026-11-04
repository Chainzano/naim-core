#pragma once

#include <nlohmann/json_fwd.hpp>

#include "naim/knowledge/client_sync_access.h"

namespace naim::knowledge {

class ClientSyncAccessCodec final {
 public:
  void Validate(const ClientSyncAccessContext& context) const;
  nlohmann::json Serialize(const ClientSyncAccessContext& context) const;
  ClientSyncAccessContext FromAuthenticatedJson(const nlohmann::json& value) const;
  nlohmann::json SyncIdentity(const ClientSyncAccessContext& context) const;
  void ValidateExpectedSyncIdentity(const nlohmann::json& request,
                                   const ClientSyncAccessContext& context) const;
};

}  // namespace naim::knowledge

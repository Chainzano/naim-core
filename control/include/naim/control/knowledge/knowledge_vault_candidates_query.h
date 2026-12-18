#pragma once

#include <optional>
#include <string>

namespace naim::controller {

// The query of a Knowledge Vault candidate list.
struct KnowledgeVaultCandidatesQuery {
  std::string service_id = "kv_default";
  // Probe the storage nodes again before the list is returned.
  bool refresh = false;
  // A text value; the service validates it.
  std::optional<std::string> checkpoint_sequence;
};

} // namespace naim::controller

#include "naim/runtime/knowledge/client_sync_plane_filter.h"

#include <nlohmann/json.hpp>

namespace naim::knowledge_runtime {

ClientSyncPlaneFilter::ClientSyncPlaneFilter(const RocksDbJsonRepository& repository,
                                             const nlohmann::json& request)
    : repository_(repository) {
  const auto plane_only = request.find("plane_only");
  plane_only_ = plane_only != request.end() && plane_only->is_boolean() && plane_only->get<bool>();
  if (!plane_only_) {
    return;
  }
  plane_id_ = request.value("plane_id", std::string{});
  selected_knowledge_ids_ = request.value("selected_knowledge_ids", std::set<std::string>{});
}

std::string ClientSyncPlaneFilter::CursorScope() const { return "plane:" + plane_id_; }

bool ClientSyncPlaneFilter::BlockVisible(const nlohmann::json& block) const {
  if (!plane_only_) {
    return true;
  }
  const auto owner = block.value("owner_plane_id", std::string{});
  return owner.empty() || owner == plane_id_ ||
         selected_knowledge_ids_.contains(block.value("knowledge_id", std::string{}));
}

bool ClientSyncPlaneFilter::RelationVisible(const nlohmann::json& relation) {
  return !plane_only_ ||
         (EndpointVisible(relation.value("from_block_id", std::string{})) &&
          EndpointVisible(relation.value("to_block_id", std::string{})));
}

bool ClientSyncPlaneFilter::EndpointVisible(const std::string& block_id) {
  const auto [entry, added] = endpoints_.try_emplace(block_id, true);
  if (added) {
    const auto block = repository_.GetJson("blocks:" + block_id);
    entry->second = !block.has_value() || BlockVisible(*block);
  }
  return entry->second;
}

}  // namespace naim::knowledge_runtime

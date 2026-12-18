#include "naim/runtime/knowledge/knowledge_index_links.h"
#include "naim/runtime/knowledge/knowledge_store.h"
#include "naim/runtime/knowledge/rocksdb_json_repository.h"

#include <algorithm>
#include <stdexcept>

namespace naim::knowledge_runtime {

using nlohmann::json;

std::size_t KnowledgeStore::CountRelations(const RocksDbJsonRepository::ReadView& view,
                                           const KnowledgeIndexLinks::View& derived,
                                           const json& block) const {
  const auto block_id = block.value("block_id", std::string{});
  std::size_t relations = 0;
  for (const auto* prefix : {"edges_out:", "edges_in:"}) {
    for (const auto& [key, relation] :
         view.ScanJsonPage(std::string(prefix) + block_id + ":", "", kMaxCountedRelations)) {
      (void)key;
      if (!IsDeletedRecord(relation)) ++relations;
    }
  }
  std::size_t remaining = kMaxDerivedRelationReads;
  bool complete = true;
  return relations + derived.Neighbors(block, remaining, complete).size();
}

bool KnowledgeStore::IsCataloged(const RocksDbJsonRepository::ReadView& view,
                                 const std::string& knowledge_id) {
  // A knowledge id can have ':' in it, so the prefix of `a` also finds the
  // keys of `a:b`; the stored knowledge id tells them apart.
  for (const auto& [key, entry] :
       view.ScanJsonPage("catalog_knowledge:" + knowledge_id + ":", "", 16)) {
    (void)key;
    if (entry.value("knowledge_id", std::string{}) == knowledge_id) return true;
  }
  return false;
}

json KnowledgeStore::StructureScan(const json& payload) const {
  if (!payload.is_object()) throw std::invalid_argument("structure scan must be an object");
  if (payload.contains("limit") && !payload.at("limit").is_number_integer()) {
    throw std::invalid_argument("limit must be an integer");
  }
  for (const auto* key : {"plane_id", "after"}) {
    if (payload.contains(key) && !payload.at(key).is_string()) {
      throw std::invalid_argument(std::string(key) + " must be a text");
    }
  }
  const auto limit = static_cast<std::size_t>(
      std::clamp(payload.value("limit", kDefaultScanLimit), 1, kMaxScanLimit));
  const auto after = payload.value("after", std::string{});
  if (!after.empty() && !after.starts_with("heads:")) {
    throw std::invalid_argument("after must be the next value of a structure scan");
  }
  // The access fields of the graph reads, without scopes: a scan does not
  // see protected or private blocks.
  const json access{
      {"plane_id", payload.value("plane_id", std::string{})},
      {"selected_knowledge_ids", payload.value("selected_knowledge_ids", json::array())}};
  const auto view = repository_->CreateReadView();
  KnowledgeIndexLinks::View derived(*index_links_, *view);
  json items = json::array();
  std::string position = after;
  std::size_t reads = 0;
  bool done = false;
  while (!done && items.size() < limit && reads < kMaxScanHeadReads) {
    const auto rows = view->ScanJsonPage("heads:", position, kScanHeadPage);
    if (rows.empty()) {
      done = true;
      break;
    }
    for (const auto& [key, head] : rows) {
      position = key;
      ++reads;
      const auto block_id = head.value("head_block_id", std::string{});
      const auto block = block_id.empty() ? std::nullopt : view->GetJson("blocks:" + block_id);
      if (block && GraphBlockVisible(*block, access)) {
        const auto knowledge_id = block->value("knowledge_id", block_id);
        items.push_back({{"block_id", block_id},
                         {"knowledge_id", knowledge_id},
                         {"title", block->value("title", std::string{})},
                         {"type", block->value("type", std::string("note"))},
                         {"relations", CountRelations(*view, derived, *block)},
                         {"cataloged", IsCataloged(*view, knowledge_id)}});
      }
      if (items.size() >= limit || reads >= kMaxScanHeadReads) break;
    }
    if (rows.size() < kScanHeadPage && position == rows.back().first) done = true;
  }
  if (!done) done = view->ScanJsonPage("heads:", position, 1).empty();
  return {{"items", items}, {"next", done ? std::string{} : position}, {"done", done}};
}

}  // namespace naim::knowledge_runtime

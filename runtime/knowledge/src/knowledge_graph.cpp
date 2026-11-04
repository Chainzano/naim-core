#include "knowledge/knowledge_store.h"
#include "knowledge/rocksdb_json_repository.h"
#include "naim/security/crypto_utils.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <set>
#include <stdexcept>

namespace naim::knowledge_runtime {
namespace {
using nlohmann::json;
bool Deleted(const json &item) {
  return item.value("deleted", false) || item.value("tombstone", false) ||
         item.value("status", std::string{}) == "deleted";
}
std::vector<std::string> Strings(const json &item) {
  std::vector<std::string> values;
  if (item.is_array())
    for (const auto &value : item) {
      if (value.is_string() && !value.get_ref<const std::string &>().empty())
        values.push_back(value.get<std::string>());
    }
  std::sort(values.begin(), values.end());
  values.erase(std::unique(values.begin(), values.end()), values.end());
  return values;
}
int Budget(const json &payload, const char *name, int initial, int maximum) {
  if (!payload.contains(name))
    return initial;
  if (!payload.at(name).is_number_integer())
    throw std::invalid_argument("Graph limits must be integers");
  return std::clamp(payload.at(name).get<int>(), 1, maximum);
}
} // namespace

json KnowledgeStore::GraphOverview(const json &payload) const {
  return ReadGraph(payload, true);
}
json KnowledgeStore::GraphNeighborhood(const json &payload) const {
  return ReadGraph(payload, false);
}

json KnowledgeStore::ReadGraph(const json &payload, bool overview) const {
  if (!payload.is_object())
    throw std::invalid_argument("Graph request must be an object");
  const auto view = repository_->CreateReadView();
  const auto snapshot =
      view->GetRaw("meta:lineage_id").value_or("vault") + ":" +
      view->GetRaw("meta:latest_event_sequence").value_or("0");
  const auto vault = view->GetRaw("meta:lineage_id").value_or("vault");
  if (payload.contains("snapshot_id") && payload.at("snapshot_id") != snapshot)
    return {{"status", "snapshot_changed"}, {"snapshot_id", snapshot}};
  const auto plane = payload.value("plane_id", std::string{});
  auto scopes = Strings(payload.value("scope_ids", json::array()));
  if (const auto scope = payload.value("scope_id", std::string{});
      !scope.empty())
    scopes.push_back(scope);
  const auto selected = Strings(payload.value("knowledge_ids", json::array()));
  const auto allowed_selection =
      Strings(payload.value("selected_knowledge_ids", json::array()));
  const std::set<std::string> selected_set(allowed_selection.begin(),
                                           allowed_selection.end());
  const auto types = Strings(payload.value("relation_types", json::array()));
  const auto direction = payload.value("direction", std::string("both"));
  if (direction != "both" && direction != "incoming" && direction != "outgoing")
    throw std::invalid_argument(
        "Graph direction must be incoming, outgoing, or both");
  const int node_limit = Budget(payload, "max_nodes", 2000, 10000);
  const int edge_limit = Budget(payload, "max_edges", 8000, 40000);
  const int depth = std::clamp(payload.value("depth", 1), 0, 4);
  const double minimum = payload.value("min_confidence", 0.0);
  if (!std::isfinite(minimum) || minimum < 0 || minimum > 1)
    throw std::invalid_argument(
        "Graph confidence must be between zero and one");
  auto cursor_binding = payload;
  cursor_binding.erase("cursor");
  cursor_binding.erase("snapshot_id");
  const auto fingerprint = naim::ComputeSha256Hex(cursor_binding.dump());
  std::string after;
  if (const auto cursor = payload.value("cursor", std::string{});
      !cursor.empty()) {
    if (cursor.size() > 8192)
      throw std::invalid_argument("Graph cursor is too large");
    const auto position =
        ClientSyncDecodeCursor(cursor, fingerprint, "graph-overview");
    if (position.at("snapshot_id") != snapshot)
      return {{"status", "snapshot_changed"}, {"snapshot_id", snapshot}};
    after = position.value("after", std::string{});
  }
  std::size_t reads = 0;
  constexpr std::size_t read_limit = 50000;
  bool partial = !after.empty();
  std::map<std::string, json> cache;
  const auto block = [&](const std::string &id) -> const json & {
    const auto found = cache.find(id);
    if (found != cache.end())
      return found->second;
    if (reads >= read_limit) {
      partial = true;
      static const json missing = nullptr;
      return missing;
    }
    ++reads;
    const auto stored = view->GetJson("blocks:" + id);
    json metadata = nullptr;
    if (stored) {
      metadata = json::object();
      for (const auto *key :
           {"block_id", "knowledge_id", "owner_plane_id", "title", "type",
            "scope_ids", "status", "deleted", "tombstone"})
        if (stored->contains(key))
          metadata[key] = stored->at(key);
      const auto data = stored->value("payload", json::object());
      metadata["payload"] = json::object();
      if (data.is_object())
        for (const auto *key :
             {"tags", "primary_tag", "memory_kind", "visibility"})
          if (data.contains(key))
            metadata["payload"][key] = data.at(key);
    }
    return cache.emplace(id, std::move(metadata)).first->second;
  };
  const auto visible = [&](const json &item) {
    if (!item.is_object() || Deleted(item) ||
        !ScopeAllowed(item.value("scope_ids", json::array()), scopes))
      return false;
    const auto body = item.value("payload", json::object());
    if (body.is_object() &&
        body.value("visibility", std::string{}) == "private" && scopes.empty())
      return false;
    return plane.empty() ||
           item.value("owner_plane_id", std::string{}) == plane ||
           selected_set.contains(item.value("knowledge_id", std::string{}));
  };
  std::map<std::string, json> nodes;
  std::map<std::string, json> edges;
  std::deque<std::pair<std::string, int>> queue;
  const auto add = [&](const std::string &id, int level) {
    if (nodes.contains(id))
      return true;
    const auto &item = block(id);
    if (!visible(item))
      return false;
    if (nodes.size() >= static_cast<std::size_t>(node_limit)) {
      partial = true;
      return false;
    }
    const auto data = item.value("payload", json::object());
    const auto head =
        view->GetJson("heads:" + item.value("knowledge_id", std::string{}));
    json node{{"id", id},
              {"block_id", id},
              {"vault_id", vault},
              {"knowledge_id", item.value("knowledge_id", id)},
              {"title", item.value("title", id)},
              {"type", item.value("type", "note")},
              {"version_state", head && head->value("head_block_id", "") == id
                                    ? "head"
                                    : "historical"},
              {"memory_kind", data.is_object()
                                  ? data.value("memory_kind", std::string{})
                                  : std::string{}},
              {"tags", data.is_object()
                           ? Strings(data.value("tags", json::array()))
                           : std::vector<std::string>{}},
              {"primary_tag", data.is_object()
                                  ? data.value("primary_tag", std::string{})
                                  : std::string{}},
              {"degree", 0},
              {"degree_complete", false},
              {"degree_basis", "authorized_graph"}};
    nodes.emplace(id, std::move(node));
    queue.emplace_back(id, level);
    return true;
  };
  const auto resolve = [&](const std::string &id) {
    if (visible(block(id)))
      return id;
    const auto head = view->GetJson("heads:" + id);
    return head ? head->value("head_block_id", std::string{}) : std::string{};
  };
  bool more_heads = false;
  if (overview) {
    bool done = false;
    while (!done && reads < read_limit &&
           nodes.size() < static_cast<std::size_t>(node_limit)) {
      const auto rows = view->ScanJsonPage("heads:", after, 128);
      if (rows.empty())
        break;
      for (const auto &[key, head] : rows) {
        after = key;
        ++reads;
        add(head.value("head_block_id", std::string{}), 0);
        if (nodes.size() >= static_cast<std::size_t>(node_limit) ||
            reads >= read_limit) {
          done = true;
          break;
        }
      }
      if (rows.size() < 128)
        break;
    }
    more_heads = !view->ScanJsonPage("heads:", after, 1).empty();
    partial = partial || more_heads;
  } else {
    auto centers = Strings(payload.value("center_ids", json::array()));
    if (centers.size() + selected.size() > 10000)
      throw std::invalid_argument("Too many graph centers");
    if (const auto center = payload.value("center_id", std::string{});
        !center.empty())
      centers.push_back(center);
    centers.insert(centers.end(), selected.begin(), selected.end());
    for (const auto &center : centers)
      add(resolve(center), 0);
  }
  const auto accepted_relation = [&](const json &relation) {
    return !Deleted(relation) &&
           ScopeAllowed(relation.value("scope_ids", json::array()), scopes) &&
           visible(block(relation.value("from_block_id", std::string{}))) &&
           visible(block(relation.value("to_block_id", std::string{})));
  };
  while (!queue.empty()) {
    const auto [id, level] = queue.front();
    queue.pop_front();
    std::set<std::string> degree_ids;
    bool degree_complete = true;
    for (const auto *prefix_name : {"edges_out:", "edges_in:"}) {
      const std::string prefix = std::string(prefix_name) + id + ":";
      std::string position;
      bool complete = false;
      while (!complete && reads < read_limit) {
        const auto rows = view->ScanJsonPage(
            prefix, position, std::min<std::size_t>(128, read_limit - reads));
        complete = rows.size() < 128;
        for (const auto &[key, relation] : rows) {
          position = key;
          ++reads;
          if (!accepted_relation(relation))
            continue;
          const auto relation_id = relation.value("relation_id", key);
          degree_ids.insert(relation_id);
          if ((!types.empty() &&
               !std::binary_search(
                   types.begin(), types.end(),
                   relation.value("type", std::string("related")))) ||
              relation.value("confidence", 1.0) < minimum)
            continue;
          const auto from = relation.value("from_block_id", std::string{});
          const auto to = relation.value("to_block_id", std::string{});
          if ((direction == "outgoing" && from != id) ||
              (direction == "incoming" && to != id))
            continue;
          if (!overview && level < depth) {
            const auto neighbor = from == id ? to : from;
            if (!nodes.contains(neighbor) && add(neighbor, level + 1)) {
              auto observed = relation;
              observed["from_block_id"] = id;
              observed["to_block_id"] = neighbor;
              RecordGraphActivity(payload, "edge.traversed", "", observed);
              RecordGraphActivity(payload, "node.read", neighbor);
            }
          }
          if (overview && level == 0) {
            add(from, 1);
            add(to, 1);
          }
          if (!nodes.contains(from) || !nodes.contains(to)) {
            if (overview)
              partial = true;
            continue;
          }
          if (edges.size() >= static_cast<std::size_t>(edge_limit) &&
              !edges.contains(relation_id)) {
            partial = true;
            continue;
          }
          edges[relation_id] = {
              {"id", relation_id},
              {"relation_id", relation_id},
              {"vault_id", vault},
              {"from_block_id", from},
              {"to_block_id", to},
              {"type", relation.value("type", "related")},
              {"directed", relation.value("type", "related") != "related"},
              {"confidence", relation.value("confidence", 1.0)}};
        }
        if (reads >= read_limit && !complete)
          degree_complete = false;
      }
      if (!complete)
        degree_complete = false;
    }
    nodes.at(id)["degree"] = degree_ids.size();
    nodes.at(id)["degree_complete"] = degree_complete;
    if (!degree_complete)
      partial = true;
  }
  json output_nodes = json::array(), output_edges = json::array();
  for (auto &[id, item] : nodes) {
    (void)id;
    output_nodes.push_back(std::move(item));
  }
  for (auto &[id, item] : edges) {
    (void)id;
    output_edges.push_back(std::move(item));
  }
  std::string next_cursor;
  if (more_heads && !read_only_)
    next_cursor =
        ClientSyncEncodeCursor({{"snapshot_id", snapshot}, {"after", after}},
                               fingerprint, "graph-overview");
  return {{"schema_version", 1},
          {"status", "ok"},
          {"vault_id", vault},
          {"snapshot_id", snapshot},
          {"nodes", output_nodes},
          {"edges", output_edges},
          {"partial", partial},
          {"next_cursor", next_cursor},
          {"max_nodes", node_limit},
          {"max_edges", edge_limit},
          {"warnings", partial ? json::array({"This is a partial graph. Expand "
                                              "a node or load the next page."})
                               : json::array()}};
}
} // namespace naim::knowledge_runtime

#include "naim/runtime/knowledge/knowledge_index_links.h"
#include "naim/runtime/knowledge/knowledge_store.h"
#include "naim/runtime/knowledge/rocksdb_json_repository.h"

#include <algorithm>
#include <set>
#include <stdexcept>

namespace naim::knowledge_runtime {
namespace {
using nlohmann::json;
constexpr std::size_t kActivityBytes = 8U * 1024U * 1024U;
constexpr std::size_t kActivityEvents = 10000;
bool Deleted(const json &item) {
  return item.value("deleted", false) || item.value("tombstone", false) ||
         item.value("status", "") == "deleted";
}
} // namespace

void KnowledgeStore::RecordGraphActivity(const json &payload,
                                         const std::string &type,
                                         const std::string &block_id,
                                         const json &relation) const {
  if (!payload.contains("_retrieval_trace"))
    return;
  const auto &trace = payload.at("_retrieval_trace");
  if (!trace.is_object() || trace.value("origin", "") != "model_retrieval" ||
      trace.value("request_id", "").empty() ||
      trace.value("request_id", "").size() > 256)
    return;
  const auto now = std::chrono::steady_clock::now();
  const auto epoch = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  std::lock_guard lock(activity_mutex_);
  if (activity_stream_id_.empty())
    activity_stream_id_ = NewId("trace");
  json event{{"schema_version", 1},
             {"event_id",
              activity_stream_id_ + ":" + std::to_string(++activity_sequence_)},
             {"stream_id", activity_stream_id_},
             {"sequence", activity_sequence_},
             {"type", type},
             {"request_id", trace.value("request_id", "")},
             {"trace_id", trace.value("trace_id", "")},
             {"span_id", trace.value("span_id", "")},
             {"plane_id", trace.value("plane_id", "")},
             {"origin", "model_retrieval"},
             {"occurred_at_ms", epoch},
             {"scope_ids", trace.value("scope_ids", json::array())}};
  if (!block_id.empty())
    event["block_id"] = block_id;
  if (!relation.empty()) {
    event["relation_id"] = relation.value("relation_id", "");
    event["from_block_id"] = relation.value("from_block_id", "");
    event["to_block_id"] = relation.value("to_block_id", "");
  }
  const auto bytes = event.dump().size();
  activity_.push_back({std::move(event), now, bytes});
  activity_bytes_ += bytes;
  while (!activity_.empty() &&
         (activity_.size() > kActivityEvents ||
          activity_bytes_ > kActivityBytes ||
          now - activity_.front().time > std::chrono::minutes(5))) {
    activity_bytes_ -= activity_.front().bytes;
    activity_.pop_front();
  }
}

json KnowledgeStore::GraphActivity(const json &payload) const {
  const auto plane = payload.value("plane_id", std::string{});
  auto scopes = JsonStringArray(payload.value("scope_ids", json::array()));
  if (const auto scope = payload.value("scope_id", std::string{});
      !scope.empty())
    scopes.push_back(scope);
  const auto filter = payload.value("request_id", std::string{});
  const auto limit = std::clamp(payload.value("limit", 512), 1, 512);
  auto since = std::max<std::int64_t>(
      0, payload.value("since_sequence", std::int64_t{0}));
  const auto expected_stream = payload.value("stream_id", std::string{});
  json candidates = json::array();
  std::string stream;
  bool gap = false;
  {
    std::lock_guard lock(activity_mutex_);
    if (activity_stream_id_.empty())
      activity_stream_id_ = NewId("trace");
    const auto now = std::chrono::steady_clock::now();
    while (!activity_.empty() &&
           now - activity_.front().time > std::chrono::minutes(5)) {
      activity_bytes_ -= activity_.front().bytes;
      activity_.pop_front();
    }
    stream = activity_stream_id_;
    if ((!expected_stream.empty() && expected_stream != stream) ||
        since > activity_sequence_) {
      gap = true;
      since = 0;
    }
    const auto oldest =
        activity_.empty()
            ? activity_sequence_ + 1
            : activity_.front().event.at("sequence").get<std::int64_t>();
    if (since < oldest - 1) {
      gap = true;
      since = oldest - 1;
    }
    for (const auto &record : activity_) {
      if (record.event.at("sequence").get<std::int64_t>() <= since)
        continue;
      candidates.push_back(record.event);
      if (candidates.size() >= static_cast<std::size_t>(limit))
        break;
    }
    if (!candidates.empty())
      since = candidates.back().at("sequence").get<std::int64_t>();
    else
      since = std::max(since, activity_sequence_);
  }
  const auto view = repository_->CreateReadView();
  const auto visible = [&](const std::string &id) {
    const auto block = view->GetJson("blocks:" + id);
    return block && GraphBlockVisible(*block, payload);
  };
  KnowledgeIndexLinks::View derived(*index_links_, *view);
  std::size_t remaining_reads = 50000;
  json events = json::array();
  for (auto event : candidates) {
    if ((!plane.empty() && event.value("plane_id", "") != plane) ||
        (!filter.empty() && event.value("request_id", "") != filter) ||
        !ScopeAllowed(event.value("scope_ids", json::array()), scopes))
      continue;
    if (event.contains("block_id") && !visible(event.at("block_id")))
      continue;
    if (event.contains("relation_id")) {
      if (!visible(event.value("from_block_id", "")) ||
          !visible(event.value("to_block_id", "")))
        continue;
      const auto key =
          view->GetRaw("relations:" + event.value("relation_id", ""));
      const auto relation = key ? view->GetJson(*key) : std::nullopt;
      if (relation) {
        if (Deleted(*relation) ||
            !ScopeAllowed(relation->value("scope_ids", json::array()), scopes))
          continue;
      } else {
        const auto source =
            view->GetJson("blocks:" + event.value("from_block_id", ""));
        if (!source)
          continue;
        bool complete = true, found = false;
        for (const auto &edge :
             derived.Neighbors(*source, remaining_reads, complete)) {
          const auto from = edge.value("from_block_id", ""),
                     to = edge.value("to_block_id", "");
          const auto event_from = event.value("from_block_id", ""),
                     event_to = event.value("to_block_id", "");
          if (edge.at("relation_id") == event.at("relation_id") &&
              ((from == event_from && to == event_to) ||
               (from == event_to && to == event_from)) &&
              ScopeAllowed(edge.value("scope_ids", json::array()), scopes)) {
            found = true;
            break;
          }
        }
        if (!found)
          continue;
      }
    }
    event.erase("scope_ids");
    events.push_back(std::move(event));
  }
  return {{"schema_version", 1},    {"stream_id", stream},
          {"next_sequence", since}, {"gap", gap},
          {"events", events},       {"retention_seconds", 300}};
}

json KnowledgeStore::RecordContextIncluded(const json &payload) const {
  if (!payload.contains("_retrieval_trace"))
    throw std::invalid_argument("An admitted retrieval trace is required");
  const auto outcome = payload.value("outcome", std::string("completed"));
  if (outcome != "completed" && outcome != "failed" && outcome != "cancelled")
    throw std::invalid_argument("Unsupported retrieval outcome");
  const auto ids =
      outcome == "completed"
          ? JsonStringArray(payload.value("block_ids", json::array()))
          : std::vector<std::string>{};
  if (ids.size() > 100)
    throw std::invalid_argument("Too many context records");
  const auto scopes = JsonStringArray(
      payload.at("_retrieval_trace").value("scope_ids", json::array()));
  for (const auto &id : ids) {
    const auto record = ReadBlock(id);
    if (record.contains("block") &&
        ScopeAllowed(record.at("block").value("scope_ids", json::array()),
                     scopes))
      RecordGraphActivity(payload, "context.included", id);
  }
  RecordGraphActivity(payload, "retrieval." + outcome);
  return {{"status", "recorded"}};
}
} // namespace naim::knowledge_runtime

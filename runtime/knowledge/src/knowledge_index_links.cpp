#include "naim/runtime/knowledge/knowledge_index_links.h"
#include "naim/security/crypto_utils.h"
#include <algorithm>
#include <chrono>
#include <map>
#include <rocksdb/write_batch.h>

namespace naim::knowledge_runtime {
namespace {
using json = nlohmann::json;
constexpr const char *kMetadata = "meta:index_links";
bool Deleted(const json &block) {
  return !block.is_object() || block.value("deleted", false) ||
         block.value("tombstone", false) ||
         block.value("status", "") == "deleted";
}
std::string Hash(const std::string &value) {
  return naim::ComputeSha256Hex(value);
}
std::string SourceKey(const std::string &generation, const std::string &id) {
  return generation + ":source:" + Hash(id);
}
std::string OutPrefix(const std::string &generation, const std::string &id) {
  return generation + ":out:" + Hash(id) + ":";
}
std::string InPrefix(const std::string &generation, const std::string &kind,
                     const std::string &id) {
  return generation + ":in:" + kind + ":" + Hash(id) + ":";
}
std::string String(const json &object, const char *key) {
  return object.contains(key) && object.at(key).is_string()
             ? object.at(key).get<std::string>()
             : std::string{};
}
} // namespace

KnowledgeIndexLinks::KnowledgeIndexLinks(
    RocksDbJsonRepository &primary, std::recursive_mutex &mutation,
    bool read_only, const std::filesystem::path &cache_path)
    : primary_(primary), mutation_(mutation), read_only_(read_only),
      cache_path_(cache_path) {}
KnowledgeIndexLinks::~KnowledgeIndexLinks() {
  worker_.request_stop();
  if (worker_.joinable())
    worker_.join();
}

void KnowledgeIndexLinks::Start() {
  try {
    if (read_only_) {
      const auto canonical = std::filesystem::weakly_canonical(primary_.path());
      const auto cache_path = std::filesystem::weakly_canonical(cache_path_);
      const auto relative = cache_path.lexically_relative(canonical);
      const auto reverse = canonical.lexically_relative(cache_path);
      if (std::filesystem::is_symlink(cache_path_) || relative.empty() ||
          (!relative.empty() && *relative.begin() != "..") ||
          (!reverse.empty() && *reverse.begin() != ".."))
        throw std::runtime_error(
            "derived archive cache must be outside canonical data");
      if (std::filesystem::create_directories(cache_path_))
        std::filesystem::permissions(cache_path_,
                                     std::filesystem::perms::owner_all);
      auto cache = std::make_unique<RocksDbJsonRepository>(cache_path_);
      cache->Open();
      cache_ = std::move(cache);
      index_ = cache_.get();
    } else
      index_ = &primary_;
    const auto lineage = primary_.GetRaw("meta:lineage_id").value_or("");
    const auto sequence =
        read_only_ ? primary_.GetRaw("meta:latest_event_sequence").value_or("0")
                   : "live";
    auto metadata = index_->CreateReadView()->GetIndexJson(kMetadata).value_or(
        json::object());
    if (metadata.value("schema_version", 0) != 1 ||
        metadata.value("lineage_id", "") != lineage ||
        metadata.value("source_sequence", "") != sequence) {
      metadata = {
          {"schema_version", 1},
          {"lineage_id", lineage},
          {"source_sequence", sequence},
          {"state", "building"},
          {"generation", Hash(naim::RandomTokenBase64(16)).substr(0, 16)},
          {"active_generation", ""},
          {"cursor", ""},
          {"scanned_heads", 0}};
      rocksdb::WriteBatch batch;
      index_->PutIndex(batch, kMetadata, metadata);
      index_->Write(batch, "initialize derived index links");
    }
    if (metadata.value("state", "") == "ready" || BuildPage())
      return;
    worker_ = std::jthread([this](std::stop_token stop) {
      try {
        while (!stop.stop_requested()) {
          if (BuildPage())
            return;
          std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
      } catch (const std::exception &) {
        failed_ = true;
      }
    });
  } catch (const std::exception &) {
    failed_ = true;
  }
}

bool KnowledgeIndexLinks::BuildPage() {
  const std::lock_guard lock(mutation_);
  auto metadata = index_->CreateReadView()->GetIndexJson(kMetadata).value();
  const auto rows =
      primary_.ScanJsonPage("heads:", metadata.value("cursor", ""), 256);
  rocksdb::WriteBatch batch;
  for (const auto &[key, head] : rows) {
    (void)key;
    if (const auto block =
            primary_.GetJson("blocks:" + head.value("head_block_id", "")))
      PutSource(batch, *block, metadata.at("generation"));
  }
  metadata["scanned_heads"] =
      metadata.value("scanned_heads", std::size_t{0}) + rows.size();
  if (!rows.empty())
    metadata["cursor"] = rows.back().first;
  const bool complete = rows.size() < 256;
  if (complete) {
    metadata["state"] = "ready";
    metadata["active_generation"] = metadata.at("generation");
  }
  index_->PutIndex(batch, kMetadata, metadata);
  index_->Write(batch, "build derived index link page");
  return complete;
}

void KnowledgeIndexLinks::EraseSource(rocksdb::WriteBatchBase &batch,
                                      const json &previous,
                                      const std::string &generation) {
  for (const auto &entry : previous.value("entries", json::array())) {
    const auto id = entry.at("id").get<std::string>();
    index_->DeleteIndex(batch,
                        OutPrefix(generation, previous.at("block_id")) + id);
    index_->DeleteIndex(batch, InPrefix(generation, entry.at("target_kind"),
                                        entry.at("target_id")) +
                                   id);
  }
  index_->DeleteIndex(batch,
                      SourceKey(generation, previous.at("knowledge_id")));
}

void KnowledgeIndexLinks::PutSource(rocksdb::WriteBatchBase &batch,
                                    const json &block,
                                    const std::string &generation,
                                    rocksdb::WriteBatchWithIndex* pending) {
  const auto knowledge = String(block, "knowledge_id");
  const auto block_id = String(block, "block_id");
  if (knowledge.empty() || block_id.empty())
    return;
  const auto source_key = SourceKey(generation, knowledge);
  const auto previous = pending
      ? index_->GetIndexJson(source_key, *pending)
      : index_->CreateReadView()->GetIndexJson(source_key);
  if (previous)
    EraseSource(batch, *previous, generation);
  if (Deleted(block))
    return;
  const auto payload = block.value("payload", json::object());
  if (!payload.is_object() || !payload.contains("links") ||
      !payload.at("links").is_array())
    return;
  std::map<std::string, json> entries;
  const auto lineage = primary_.GetRaw("meta:lineage_id").value_or("");
  for (const auto &link : payload.at("links")) {
    if (!link.is_object())
      continue;
    const auto target_knowledge = String(link, "knowledge_id");
    const auto target_block = String(link, "block_id");
    if (target_knowledge.empty() && target_block.empty())
      continue;
    if (!target_knowledge.empty() && !target_block.empty()) {
      const auto hinted = primary_.GetJson("blocks:" + target_block, pending);
      if (hinted && hinted->value("knowledge_id", "") != target_knowledge)
        continue;
    }
    const std::string kind = target_knowledge.empty() ? "block" : "knowledge";
    const auto target =
        target_knowledge.empty() ? target_block : target_knowledge;
    const auto id =
        "idx_" + Hash(json::array({lineage, knowledge, kind, target}).dump());
    entries[id] = {{"id", id},
                   {"source_knowledge_id", knowledge},
                   {"source_block_id", block_id},
                   {"target_kind", kind},
                   {"target_id", target},
                   {"target_block_hint", target_block},
                   {"link_kind", String(link, "kind")}};
  }
  if (entries.empty())
    return;
  json values = json::array();
  for (const auto &[id, entry] : entries) {
    index_->PutIndex(batch, OutPrefix(generation, block_id) + id, entry);
    index_->PutIndex(
        batch,
        InPrefix(generation, entry.at("target_kind"), entry.at("target_id")) +
            id,
        entry);
    values.push_back(entry);
  }
  index_->PutIndex(batch, SourceKey(generation, knowledge),
                   {{"knowledge_id", knowledge},
                    {"block_id", block_id},
                    {"entries", values}});
}

void KnowledgeIndexLinks::UpdateSource(rocksdb::WriteBatchBase &batch,
                                       const json &block,
                                       rocksdb::WriteBatchWithIndex* pending) {
  if (read_only_ || !index_)
    return;
  const auto metadata = index_->CreateReadView()->GetIndexJson(kMetadata);
  if (metadata && metadata->is_object() && metadata->contains("generation") &&
      metadata->at("generation").is_string())
    PutSource(batch, block, metadata->at("generation"), pending);
}
void KnowledgeIndexLinks::RemoveSource(rocksdb::WriteBatchBase &batch,
                                       const json &block) {
  if (read_only_ || !index_)
    return;
  const auto view = index_->CreateReadView();
  const auto metadata = view->GetIndexJson(kMetadata);
  if (!metadata || !metadata->is_object() ||
      !metadata->contains("generation") ||
      !metadata->at("generation").is_string())
    return;
  const auto generation = metadata->at("generation").get<std::string>();
  const auto previous =
      view->GetIndexJson(SourceKey(generation, String(block, "knowledge_id")));
  if (previous && previous->value("block_id", "") == String(block, "block_id"))
    EraseSource(batch, *previous, generation);
}

KnowledgeIndexLinks::View::View(const KnowledgeIndexLinks &owner,
                                const RocksDbJsonRepository::ReadView &primary)
    : primary_(primary), index_(&primary), failed_(owner.failed_) {
  if (owner.read_only_) {
    if (owner.cache_) {
      cache_ = owner.cache_->CreateReadView();
      index_ = cache_.get();
    } else
      index_ = nullptr;
  }
  try {
    metadata_ = index_
                    ? index_->GetIndexJson(kMetadata).value_or(json::object())
                    : json::object();
    generation_ = metadata_.value("active_generation", "");
  } catch (const std::exception &) {
    failed_ = true;
    index_ = nullptr;
    metadata_ = json::object();
  }
}
json KnowledgeIndexLinks::View::Status() const {
  return {{"schema_version", 1},
          {"state", failed_ ? "failed" : metadata_.value("state", "building")},
          {"generation", generation_}};
}
json KnowledgeIndexLinks::Status() const {
  const auto primary = primary_.CreateReadView();
  return View(*this, *primary).Status();
}

json KnowledgeIndexLinks::View::Resolve(const json &entry) const {
  const auto source_head = primary_.GetJson(
      "heads:" + entry.at("source_knowledge_id").get<std::string>());
  const auto source_id = entry.at("source_block_id").get<std::string>();
  if (!source_head || source_head->value("head_block_id", "") != source_id)
    return nullptr;
  const auto source = primary_.GetJson("blocks:" + source_id);
  if (!source || Deleted(*source) ||
      source->value("knowledge_id", "") !=
          entry.at("source_knowledge_id").get<std::string>())
    return nullptr;
  auto target_id = entry.at("target_id").get<std::string>();
  if (entry.at("target_kind") == "knowledge") {
    const auto head = primary_.GetJson("heads:" + target_id);
    if (!head)
      return nullptr;
    const auto hint = String(entry, "target_block_hint");
    if (!hint.empty()) {
      const auto hinted = primary_.GetJson("blocks:" + hint);
      if (hinted && hinted->value("knowledge_id", "") != target_id)
        return nullptr;
    }
    target_id = head->value("head_block_id", "");
  }
  const auto target = primary_.GetJson("blocks:" + target_id);
  if (!target || Deleted(*target))
    return nullptr;
  return {{"id", entry.at("id")},
          {"relation_id", entry.at("id")},
          {"from_block_id", source_id},
          {"to_block_id", target_id},
          {"source_knowledge_id", entry.at("source_knowledge_id")},
          {"target_knowledge_id", target->value("knowledge_id", "")},
          {"type", "index_entry"},
          {"origin", "index_payload"},
          {"link_kind", entry.value("link_kind", "")},
          {"directed", true},
          {"confidence", 1.0},
          {"scope_ids", source->value("scope_ids", json::array())}};
}

std::vector<json> KnowledgeIndexLinks::View::Neighbors(
    const json &block, std::size_t &remaining_reads, bool &complete) const {
  if (!index_ || generation_.empty() || failed_) {
    complete = false;
    return {};
  }
  const auto id = String(block, "block_id"),
             knowledge = String(block, "knowledge_id");
  std::map<std::string, json> result;
  for (const auto &prefix : {OutPrefix(generation_, id),
                             InPrefix(generation_, "knowledge", knowledge),
                             InPrefix(generation_, "block", id)}) {
    std::string after;
    while (true) {
      // One entry plus at most six primary lookups in Resolve.
      const auto count = std::min<std::size_t>(128, remaining_reads / 7);
      if (count == 0) {
        complete = false;
        break;
      }
      const auto rows = index_->ScanIndexJsonPage(prefix, after, count);
      remaining_reads -= rows.size() * 7;
      for (const auto &[key, entry] : rows) {
        (void)key;
        auto edge = Resolve(entry);
        if (edge.is_object() &&
            (edge.at("from_block_id") == id || edge.at("to_block_id") == id)) {
          const auto edge_id = edge.at("id").get<std::string>();
          result[edge_id] = std::move(edge);
        }
      }
      if (rows.size() < count)
        break;
      after = rows.back().first;
    }
  }
  std::vector<json> values;
  for (auto &[key, value] : result) {
    (void)key;
    values.push_back(std::move(value));
  }
  return values;
}

} // namespace naim::knowledge_runtime

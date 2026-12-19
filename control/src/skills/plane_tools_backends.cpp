#include "naim/control/skills/plane_tools_service.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include "naim/control/auth/plane_service_tokens.h"
#include "naim/control/browsing/plane_browsing_service.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/interaction/interaction_request_payload_support.h"
#include "naim/control/knowledge/knowledge_owner_identity.h"
#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/control/skills/plane_skill_egress_grant_service.h"
#include "naim/control/skills/plane_skill_runner_client.h"
#include "naim/core/runtime_http_policy.h"
#include "naim/http/controller_http_server_support.h"
#include "naim/http/controller_http_transport.h"
#include "naim/knowledge/knowledge_types.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr int kMaxSearchResults = 20;
constexpr std::size_t kMaxFetchTextBytes = 256 * 1024;
constexpr std::size_t kMaxSkillDataKeyBytes = 128;
constexpr std::size_t kMaxSkillDataValueBytes = 64 * 1024;
constexpr std::size_t kMaxSkillDataTitleChars = 200;
constexpr std::size_t kMaxVersionIdBytes = 128;
constexpr long long kMinSkillDataExpirySeconds = 60;
constexpr long long kMaxSkillDataExpirySeconds = 365LL * 24 * 3600;
// The expired keys that one put deletes at most.
constexpr int kExpiredKeysPerPut = 20;

json Receipt(const std::string& op, const std::string& target, const std::string& status,
             std::size_t bytes) {
  return json{{"op", op},
              {"target", target},
              {"status", status},
              {"bytes", bytes},
              {"at", ControllerTimeSupport::UtcNowSqlTimestamp()}};
}

std::string KnowledgeServiceId(const naim::DesiredState& state) {
  const auto service_id = state.knowledge ? state.knowledge->service_id : std::string{};
  return service_id.empty() ? "kv_default" : service_id;
}

bool IsBlockId(const std::string& value) {
  return !value.empty() && value.size() <= 200 &&
         value.find_first_not_of('.') != std::string::npos &&
         std::all_of(value.begin(), value.end(), [](unsigned char ch) {
           return std::isalnum(ch) != 0 || ch == '-' || ch == '_' || ch == '.' || ch == ':';
         });
}

// The Knowledge Vault scope fields of a request body, with the same rules as
// the interaction knowledge context.
json ApplyScope(const PlaneToolsScope& scope, json body) {
  json payload = json::object();
  if (!scope.knowledge_scope_id.empty()) payload["knowledge_scope_id"] = scope.knowledge_scope_id;
  try {
    return InteractionRequestPayloadSupport{}.ApplyKnowledgeScope(payload, std::move(body),
                                                                  scope.owner_kind,
                                                                  scope.owner_scope);
  } catch (const std::invalid_argument&) {
    throw PlaneCtxError("invalid_knowledge_scope", json(nullptr));
  }
}

// The scopes of a request body: scope_ids, or the one scope_id.
std::vector<std::string> RequestedScopes(const json& body) {
  std::vector<std::string> scopes;
  for (const auto& scope : body.value("scope_ids", json::array())) {
    if (scope.is_string()) scopes.push_back(scope.get<std::string>());
  }
  if (body.value("scope_id", json()).is_string()) {
    scopes.push_back(body.at("scope_id").get<std::string>());
  }
  return scopes;
}

std::int64_t NowEpochMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// A block whose payload expiry has passed is absent.
bool Expired(const json& block) {
  const auto payload = block.value("payload", json::object());
  const auto expiry = payload.is_object() ? payload.value("expires_at_epoch_ms", json(0)) : json(0);
  return expiry.is_number_integer() && expiry.get<std::int64_t>() > 0 &&
         expiry.get<std::int64_t>() <= NowEpochMs();
}

HttpResponse SendThroughVaultService(const ControlSettings& settings,
                                     const PlaneToolsScope& scope, const std::string& method,
                                     const std::string& path, const json& body,
                                     int timeout_ms) {
  KnowledgeVaultRequest request;
  request.method = method;
  request.service_id = KnowledgeServiceId(scope.desired_state);
  request.content_type = "application/json";
  if (!body.is_null()) request.body = body.dump();
  // The controller checked the call owner: the runtime may show its private
  // data.
  std::vector<std::string> admitted;
  if (!scope.owner_scope.empty()) admitted.push_back(scope.owner_scope);
  return KnowledgeVaultService(settings)
      .ProxyOwnerRequest(scope.db_path, request, path, timeout_ms, admitted)
      .runtime.AsAnswer();
}

PlaneCtxReply KnowledgeSearch(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                              const std::string& op, const json& args, int timeout_ms) {
  const auto query = args.value("query", json()).is_string() ? args.at("query").get<std::string>()
                                                             : std::string{};
  if (query.empty() || query.size() > 4096) {
    throw PlaneCtxError("invalid_query", Receipt(op, "", "error", 0));
  }
  const auto limit = args.value("limit", json(10));
  const auto body = ApplyScope(
      scope, json{{"plane_id", scope.desired_state.plane_name},
                  {"query", query},
                  {"limit", std::clamp(limit.is_number_integer() ? limit.get<int>() : 10, 1,
                                       kMaxSearchResults)},
                  {"selected_knowledge_ids", scope.selected_knowledge_ids}});
  const auto target = KnowledgeServiceId(scope.desired_state);
  const auto response = send(scope, "POST", "/v1/search", body, timeout_ms);
  const auto parsed = json::parse(response.body, nullptr, false);
  if (response.status_code != 200 || !parsed.is_object() ||
      !parsed.value("results", json(nullptr)).is_array()) {
    throw PlaneCtxError("knowledge_unavailable",
                        Receipt(op, target, "error", response.body.size()));
  }
  json results = json::array();
  for (const auto& item : parsed.at("results")) {
    if (!item.is_object() || item.value("mode", std::string{}) == "redacted") continue;
    results.push_back(json{{"blockId", item.value("block_id", std::string{})},
                           {"knowledgeId", item.value("knowledge_id", std::string{})},
                           {"title", item.value("title", std::string{})},
                           {"summary", item.value("summary", std::string{})},
                           {"score", item.value("score", 0.0)}});
  }
  return PlaneCtxReply{std::move(results), Receipt(op, target, "ok", response.body.size())};
}

PlaneCtxReply KnowledgeRead(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                            const std::string& op, const json& args, int timeout_ms) {
  const auto block_id = args.value("blockId", json()).is_string()
                            ? args.at("blockId").get<std::string>()
                            : std::string{};
  if (!IsBlockId(block_id)) throw PlaneCtxError("invalid_block_id", Receipt(op, "", "error", 0));
  const auto response = send(scope, "GET", "/v1/blocks/" + block_id, nullptr, timeout_ms);
  const auto parsed = json::parse(response.body, nullptr, false);
  const auto block = parsed.is_object() ? parsed.value("block", json(nullptr)) : json(nullptr);
  const auto receipt_status = [&](const std::string& status) {
    return Receipt(op, block_id, status, response.body.size());
  };
  if (response.status_code != 200 || !block.is_object() ||
      parsed.value("status", std::string{}) == "deleted") {
    throw PlaneCtxError("not_found", receipt_status("error"));
  }
  // The rule of the Knowledge Vault search: a block that the plane owns or
  // that the plane selects, in the scope of the call owner, not expired, and
  // a private block only for a scoped request.
  const auto knowledge_id = block.value("knowledge_id", std::string{});
  const auto& selected = scope.selected_knowledge_ids;
  const bool in_plane =
      block.value("owner_plane_id", std::string{}) == scope.desired_state.plane_name ||
      std::find(selected.begin(), selected.end(), knowledge_id) != selected.end();
  const auto access = ApplyScope(scope, json::object());
  const auto requested = RequestedScopes(access);
  const auto payload = block.value("payload", json::object());
  const bool hidden = payload.is_object() && payload.value("visibility", json()) == "private" &&
                      requested.empty();
  if (!in_plane || hidden || Expired(block) ||
      !naim::knowledge::KnowledgeScopeAllowed(block.value("scope_ids", json::array()), requested,
                                              access.value("owner_scope", std::string{}))) {
    throw PlaneCtxError("not_found", receipt_status("error"));
  }
  return PlaneCtxReply{json{{"blockId", block_id},
                            {"knowledgeId", knowledge_id},
                            {"versionId", block.value("version_id", std::string{})},
                            {"title", block.value("title", std::string{})},
                            {"type", block.value("type", std::string{})},
                            {"body", block.value("body", std::string{})}},
                       receipt_status("ok")};
}

// --- Skill data: the keys that program skills keep in the Knowledge Vault ---

json DataReceipt(const std::string& op, const std::string& block_id, std::size_t bytes,
                 const std::string& version_id = {}) {
  json receipt{{"op", op},
               {"blockId", block_id},
               {"bytes", bytes},
               {"at", ControllerTimeSupport::UtcNowSqlTimestamp()}};
  if (!version_id.empty()) receipt["versionId"] = version_id;
  return receipt;
}

// One key of the namespace (plane, owner, root skill) of a call. The
// controller derives the block id; the program never chooses it.
struct SkillDataKey {
  std::string plane;
  std::string owner_key;
  std::string key;
  std::string key_sha256;
  std::string block_id;
};

std::string ArgText(const json& args, const char* name) {
  const auto value = args.value(name, json());
  return value.is_string() ? value.get<std::string>() : std::string{};
}

SkillDataKey ResolveSkillDataKey(const PlaneToolsScope& scope, const std::string& op,
                                 const json& args, const std::string& effect) {
  const auto error = [&](const std::string& code) {
    return PlaneCtxError(code, DataReceipt(op, "", 0));
  };
  if (std::find(scope.effects.begin(), scope.effects.end(), effect) == scope.effects.end()) {
    throw error("effect_not_allowed");
  }
  SkillDataKey item;
  item.plane = scope.desired_state.plane_name;
  item.owner_key = KnowledgeOwnerIdentity::OwnerKey(scope.owner_kind, scope.owner_user_id);
  // The key of a secured connection changes with each session: its data
  // would stay without an owner.
  if (item.owner_key.empty() || scope.owner_scope.empty() ||
      (effect == "write" && item.owner_key.starts_with("secured_connection:"))) {
    throw error("owner_required");
  }
  if (scope.root_skill_id.empty()) throw error("not_supported");
  item.key = ArgText(args, "key");
  if (item.key.empty() || item.key.size() > kMaxSkillDataKeyBytes ||
      std::any_of(item.key.begin(), item.key.end(),
                  [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; })) {
    throw error("invalid_key");
  }
  item.key_sha256 = naim::ComputeSha256Hex(item.key);
  item.block_id = KnowledgeOwnerIdentity::SkillDataBlockId(
      KnowledgeOwnerIdentity::Secret(scope.db_path), item.plane, item.owner_key,
      scope.root_skill_id, item.key);
  return item;
}

// Writes of one namespace run one at a time in this process: the quota
// count, the expiry cleanup and the write of a key do not interleave. The
// store transaction of UpsertSkillDataKey keeps the quota across processes.
std::shared_ptr<std::mutex> NamespaceLock(const std::string& name) {
  static std::mutex guard;
  static std::map<std::string, std::weak_ptr<std::mutex>> locks;
  const std::lock_guard lock(guard);
  for (auto it = locks.begin(); it != locks.end();) {
    it = it->second.expired() ? locks.erase(it) : std::next(it);
  }
  auto& slot = locks[name];
  auto mutex = slot.lock();
  if (!mutex) {
    mutex = std::make_shared<std::mutex>();
    slot = mutex;
  }
  return mutex;
}

std::size_t Utf8Chars(const std::string& text) {
  return static_cast<std::size_t>(std::count_if(text.begin(), text.end(), [](unsigned char ch) {
    return (ch & 0xC0) != 0x80;
  }));
}

std::string Writer(const PlaneToolsScope& scope) {
  return "skill:" + scope.skill_id + "@" + std::to_string(scope.skill_version);
}

// One Knowledge Vault request of a skill data operation. A failed transport
// is the task error knowledge_unavailable.
HttpResponse SendData(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                      const std::string& op, const std::string& block_id,
                      const std::string& method, const std::string& path, const json& body,
                      int timeout_ms) {
  try {
    return send(scope, method, path, body, timeout_ms);
  } catch (const std::exception&) {
    throw PlaneCtxError("knowledge_unavailable", DataReceipt(op, block_id, 0));
  }
}

// Removes blocks with their values (not a deletion record). Returns the ids
// of the blocks that existed.
std::vector<std::string> PurgeData(const PlaneKnowledgeTransport& send,
                                   const PlaneToolsScope& scope, const std::string& op,
                                   const std::vector<std::string>& block_ids,
                                   const std::string& reason, int timeout_ms) {
  const auto response =
      SendData(send, scope, op, block_ids.front(), "POST", "/v1/blocks/purge-batch",
               json{{"block_ids", block_ids}, {"reason", reason}, {"purged_by", Writer(scope)}},
               timeout_ms);
  const auto parsed = json::parse(response.body, nullptr, false);
  if (response.status_code != 200 || !parsed.is_object() ||
      !parsed.value("purged", json()).is_array()) {
    throw PlaneCtxError("knowledge_unavailable",
                        DataReceipt(op, block_ids.front(), response.body.size()));
  }
  std::vector<std::string> purged;
  for (const auto& id : parsed.at("purged")) {
    if (id.is_string()) purged.push_back(id.get<std::string>());
  }
  return purged;
}

// Purges the expired keys of the namespace. A failure keeps the rows for a
// later put; an expired key is absent anyway.
void PurgeExpiredSkillData(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                           naim::ControllerStore& store, const SkillDataKey& item,
                           const std::string& op, std::int64_t now_ms, int timeout_ms) {
  const auto rows = store.LoadExpiredSkillDataKeys(item.plane, item.owner_key,
                                                   scope.root_skill_id, now_ms,
                                                   kExpiredKeysPerPut);
  if (rows.empty()) return;
  std::vector<std::string> block_ids;
  for (const auto& row : rows) block_ids.push_back(row.block_id);
  try {
    PurgeData(send, scope, op, block_ids, "skill_data_expired", timeout_ms);
  } catch (const PlaneCtxError&) {
    return;
  }
  for (const auto& row : rows) {
    store.DeleteSkillDataKey(item.plane, item.owner_key, scope.root_skill_id, row.key_sha256);
  }
}

// The current block of a key, or null.
json CurrentBlock(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                  const std::string& op, const SkillDataKey& item, int timeout_ms) {
  const auto response =
      SendData(send, scope, op, item.block_id, "GET", "/v1/blocks/" + item.block_id, nullptr,
               timeout_ms);
  if (response.status_code == 404) return json(nullptr);
  const auto parsed = json::parse(response.body, nullptr, false);
  const auto block = parsed.is_object() ? parsed.value("block", json()) : json();
  if (response.status_code != 200 || !block.is_object()) {
    throw PlaneCtxError("knowledge_unavailable",
                        DataReceipt(op, item.block_id, response.body.size()));
  }
  // Only a current block of this owner and namespace is the value of the key.
  const auto payload = block.value("payload", json::object());
  if (parsed.value("status", std::string{}) == "deleted" ||
      block.value("owner_plane_id", std::string{}) != item.plane ||
      block.value("type", std::string{}) != "skill_data" ||
      block.value("scope_ids", json::array()) != json::array({scope.owner_scope}) ||
      !payload.is_object() || !payload.contains("value") ||
      payload.value("key", std::string{}) != item.key ||
      payload.value("rootSkillId", std::string{}) != scope.root_skill_id) {
    return json(nullptr);
  }
  return block;
}

PlaneCtxReply KnowledgePut(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                           const std::string& op, const json& args, int timeout_ms) {
  const auto item = ResolveSkillDataKey(scope, op, args, "write");
  const auto invalid = [&](const std::string& code) {
    return PlaneCtxError(code, DataReceipt(op, item.block_id, 0));
  };
  if (!args.contains("value")) throw invalid("invalid_arguments");
  const auto& value = args.at("value");
  const auto value_text = value.dump();
  if (value_text.size() > kMaxSkillDataValueBytes) throw invalid("value_too_large");
  const auto title_arg = args.value("title", json());
  if (!title_arg.is_null() &&
      (!title_arg.is_string() || title_arg.get<std::string>().empty() ||
       Utf8Chars(title_arg.get<std::string>()) > kMaxSkillDataTitleChars)) {
    throw invalid("invalid_arguments");
  }
  const auto expiry_arg = args.value("expiresInSeconds", json());
  if (!expiry_arg.is_null() &&
      (!expiry_arg.is_number_integer() || expiry_arg.get<long long>() < kMinSkillDataExpirySeconds ||
       expiry_arg.get<long long>() > kMaxSkillDataExpirySeconds)) {
    throw invalid("invalid_arguments");
  }
  const auto expected = args.value("expectedVersionId", json());
  if (!expected.is_null() &&
      (!expected.is_string() || expected.get<std::string>().size() > kMaxVersionIdBytes)) {
    throw invalid("invalid_arguments");
  }
  const auto title = title_arg.is_string() ? title_arg.get<std::string>() : item.key;

  const auto lock = NamespaceLock(item.plane + "\n" + item.owner_key + "\n" + scope.root_skill_id);
  const std::lock_guard namespace_guard(*lock);
  // A replay of an operation that the vault already did returns its result.
  if (!scope.operation_id.empty()) {
    const auto current = CurrentBlock(send, scope, op, item, timeout_ms);
    const auto operation =
        current.is_object() ? current.at("payload").value("operation", json()) : json();
    if (operation.is_object() && operation.value("id", std::string{}) == scope.operation_id) {
      const auto version_id = current.value("version_id", std::string{});
      return PlaneCtxReply{json{{"blockId", item.block_id},
                                {"versionId", version_id},
                                {"created", operation.value("created", false)}},
                           DataReceipt(op, item.block_id, value_text.size(), version_id)};
    }
  }
  naim::ControllerStore store(scope.db_path);
  store.Initialize();
  const auto now_ms = NowEpochMs();
  PurgeExpiredSkillData(send, scope, store, item, op, now_ms, timeout_ms);
  const auto existing =
      store.LoadSkillDataKey(item.plane, item.owner_key, scope.root_skill_id, item.key_sha256);
  const bool expired =
      existing && existing->expires_at != 0 && existing->expires_at <= now_ms;
  const bool created = !existing || expired;
  // The value of an expired key goes before the new write.
  if (expired) PurgeData(send, scope, op, {item.block_id}, "skill_data_expired", timeout_ms);

  const std::int64_t expires_at =
      expiry_arg.is_null() ? 0 : now_ms + expiry_arg.get<std::int64_t>() * 1000;
  json payload{{"value", value},
               {"key", item.key},
               {"rootSkillId", scope.root_skill_id},
               {"skillId", scope.skill_id},
               {"version", scope.skill_version},
               {"operation", {{"id", scope.operation_id}, {"created", created}}}};
  if (expires_at > 0) payload["expires_at_epoch_ms"] = expires_at;
  json block{{"block_id", item.block_id},
             {"knowledge_id", item.block_id},
             {"owner_plane_id", item.plane},
             {"type", "skill_data"},
             {"title", title},
             {"body", value.is_string() ? value.get<std::string>() : value_text},
             {"scope_ids", json::array({scope.owner_scope})},
             {"created_by", Writer(scope)},
             {"payload", payload}};
  if (expected.is_string()) {
    block["expected_version_id"] = expected;
  } else {
    // The same title and value give the same version.
    block["version_id"] =
        "v" + naim::ComputeSha256Hex(json{{"title", title}, {"value", value}}.dump()).substr(0, 32);
  }

  naim::SkillDataKeyRecord row;
  row.plane_name = item.plane;
  row.owner_key = item.owner_key;
  row.root_skill_id = scope.root_skill_id;
  row.key_sha256 = item.key_sha256;
  row.block_id = item.block_id;
  row.bytes = static_cast<std::int64_t>(value_text.size());
  row.expires_at = expires_at;
  // A new key takes its place in the quota before the write. A write with an
  // unknown outcome (no answer, a server error) may have stored the block, so
  // the key keeps its place; get gives null and delete frees it.
  if (created && !store.UpsertSkillDataKey(row, now_ms, kMaxSkillDataKeys)) {
    throw invalid("quota_exceeded");
  }
  const auto response =
      SendData(send, scope, op, item.block_id, "POST", "/v1/blocks", block, timeout_ms);
  const auto parsed = json::parse(response.body, nullptr, false);
  const auto written = parsed.is_object() ? parsed.value("block", json()) : json();
  if (response.status_code != 201 || !written.is_object()) {
    // A refused write stored nothing: a new key without an earlier row
    // gives its place back.
    if (!existing && response.status_code >= 400 && response.status_code < 500) {
      store.DeleteSkillDataKey(item.plane, item.owner_key, scope.root_skill_id, item.key_sha256);
    }
    if (response.status_code == 409) throw invalid("version_conflict");
    throw PlaneCtxError("knowledge_unavailable",
                        DataReceipt(op, item.block_id, response.body.size()));
  }
  if (!created && !store.UpsertSkillDataKey(row, NowEpochMs(), kMaxSkillDataKeys)) {
    // The key expired during the write and the namespace is full.
    PurgeData(send, scope, op, {item.block_id}, "skill_data_quota", timeout_ms);
    store.DeleteSkillDataKey(item.plane, item.owner_key, scope.root_skill_id, item.key_sha256);
    throw invalid("quota_exceeded");
  }
  const auto version_id = written.value("version_id", std::string{});
  return PlaneCtxReply{
      json{{"blockId", item.block_id}, {"versionId", version_id}, {"created", created}},
      DataReceipt(op, item.block_id, value_text.size(), version_id)};
}

PlaneCtxReply KnowledgeGet(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                           const std::string& op, const json& args, int timeout_ms) {
  const auto item = ResolveSkillDataKey(scope, op, args, "read");
  const auto block = CurrentBlock(send, scope, op, item, timeout_ms);
  if (!block.is_object() || Expired(block)) {
    return PlaneCtxReply{json(nullptr), DataReceipt(op, item.block_id, 0)};
  }
  const auto version_id = block.value("version_id", std::string{});
  const auto& value = block.at("payload").at("value");
  return PlaneCtxReply{json{{"blockId", item.block_id},
                            {"versionId", version_id},
                            {"value", value},
                            {"title", block.value("title", std::string{})},
                            {"updatedAt", block.value("created_at", std::string{})}},
                       DataReceipt(op, item.block_id, value.dump().size(), version_id)};
}

PlaneCtxReply KnowledgeDelete(const PlaneKnowledgeTransport& send, const PlaneToolsScope& scope,
                              const std::string& op, const json& args, int timeout_ms) {
  const auto item = ResolveSkillDataKey(scope, op, args, "write");
  const auto lock = NamespaceLock(item.plane + "\n" + item.owner_key + "\n" + scope.root_skill_id);
  const std::lock_guard namespace_guard(*lock);
  naim::ControllerStore store(scope.db_path);
  store.Initialize();
  const auto purged = PurgeData(send, scope, op, {item.block_id}, "skill_data_deleted", timeout_ms);
  store.DeleteSkillDataKey(item.plane, item.owner_key, scope.root_skill_id, item.key_sha256);
  return PlaneCtxReply{json{{"deleted", !purged.empty()}}, DataReceipt(op, item.block_id, 0)};
}

PlaneCtxReply HttpGet(const ControllerNodeNames& nodes, const PlaneToolsScope& scope,
                      const std::string& op, const json& args, int timeout_ms) {
  const auto url = args.value("url", json()).is_string() ? args.at("url").get<std::string>()
                                                         : std::string{};
  if (url.empty() || url.size() > 4096) throw PlaneCtxError("invalid_url", Receipt(op, "", "error", 0));
  const PlaneBrowsingService browsing(nodes);
  if (!browsing.IsEnabled(scope.desired_state)) {
    throw PlaneCtxError("not_supported", Receipt(op, url, "error", 0));
  }
  // The rest of the call time, within the WebGateway response limit.
  const auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(
                         naim::core::WebGatewayResponseTimeout("POST"))
                         .count();
  // The outbound broker reads only with the device grant of this package and
  // only the URLs of its signed templates.
  std::optional<naim::SkillEgressGrantRecord> grant;
  {
    naim::ControllerStore store(scope.db_path);
    store.Initialize();
    grant = store.LoadActiveSkillEgressGrant(scope.desired_state.plane_name, scope.skill_id,
                                             scope.package_sha256, NowEpochMs());
  }
  if (!grant) throw PlaneCtxError("egress_grant_required", Receipt(op, url, "error", 0));
  const auto authorization = PlaneSkillEgressGrantService(nodes).ReadAuthorization(
      grant->authorization_json, scope.skill_id, scope.package_sha256);
  if (authorization.is_null()) {
    throw PlaneCtxError("egress_grant_required", Receipt(op, url, "error", 0));
  }
  const json request{{"url", url}, {"egress_authorization", authorization}};
  std::string error_code;
  std::string error_message;
  const auto result = browsing.ProxyPlaneBrowsingRequest(
      scope.db_path, scope.desired_state, "POST", "/fetch", request.dump(), &error_code,
      &error_message, static_cast<int>(std::min<long long>(timeout_ms, limit)));
  if (!result) {
    throw PlaneCtxError(error_code.empty() ? "fetch_failed" : error_code,
                        Receipt(op, url, "error", 0));
  }
  const auto response = result->AsAnswer();
  const auto parsed = json::parse(response.body, nullptr, false);
  if (response.status_code != 200 || !parsed.is_object()) {
    // The WebGateway sends {"error": {"code", "message"}}; older answers
    // send {"error": "<code>"}.
    const auto error = parsed.is_object() ? parsed.value("error", json()) : json();
    const auto code = error.is_string() ? error.get<std::string>()
                      : error.is_object() && error.value("code", json()).is_string()
                          ? error.at("code").get<std::string>()
                          : std::string{};
    throw PlaneCtxError(code.empty() ? "fetch_failed" : code,
                        Receipt(op, url, "error", response.body.size()));
  }
  const auto text = parsed.value("visible_text", json()).is_string()
                        ? parsed.at("visible_text").get<std::string>()
                        : std::string{};
  return PlaneCtxReply{json{{"url", parsed.value("url", json(url))},
                            {"finalUrl", parsed.value("final_url", json(url))},
                            {"contentType", parsed.value("content_type", json(""))},
                            {"title", parsed.value("title", json(nullptr))},
                            {"text", TruncateUtf8(text, kMaxFetchTextBytes)},
                            {"truncated", text.size() > kMaxFetchTextBytes}},
                       Receipt(op, url, "ok", response.body.size())};
}

// The JSON answer of a plane service is at most this size.
constexpr std::size_t kMaxServiceBodyBytes = 256 * 1024;

// service.get: a GET to a read-only HTTP service that the operator set for the
// plane (skills.programs.services). The controller adds the bearer token of
// the service; the program never sees it.
PlaneCtxReply ServiceGet(const PlaneToolsScope& scope, const std::string& op, const json& args,
                         int timeout_ms) {
  const auto text = [&](const char* field) {
    return args.value(field, json()).is_string() ? args.at(field).get<std::string>()
                                                 : std::string{};
  };
  const auto name = text("service");
  const auto path = text("path");
  const auto target = name + path;
  const auto params = args.value("params", json::object());
  if (name.empty() || path.empty() || path.size() > 1024 || path.front() != '/' ||
      path.find("..") != std::string::npos ||
      path.find_first_of("?# \t\r\n\\") != std::string::npos || !params.is_object() ||
      params.size() > 32) {
    throw PlaneCtxError("invalid_arguments", Receipt(op, target, "error", 0));
  }
  std::string query;
  for (const auto& [key, value] : params.items()) {
    if (key.empty() || key.size() > 64 || !value.is_string() ||
        value.get_ref<const std::string&>().size() > 1024) {
      throw PlaneCtxError("invalid_arguments", Receipt(op, target, "error", 0));
    }
    query += (query.empty() ? "?" : "&") + ControllerHttpServerSupport::UrlEncode(key) + "=" +
             ControllerHttpServerSupport::UrlEncode(value.get<std::string>());
  }
  const auto& state = scope.desired_state;
  const naim::SkillsSettings::ProgramService* service = nullptr;
  if (state.skills) {
    for (const auto& item : state.skills->program_services) {
      if (item.name == name) service = &item;
    }
  }
  if (service == nullptr) throw PlaneCtxError("service_not_found", Receipt(op, target, "error", 0));
  naim::ControllerStore store(scope.db_path);
  store.Initialize();
  const auto token = PlaneServiceTokens(store).Load(state.plane_name, name);
  if (!token || token->empty()) {
    throw PlaneCtxError("service_credential_missing", Receipt(op, target, "error", 0));
  }
  HttpResponse response;
  try {
    const auto endpoint = ParseControllerEndpointTarget(service->url);
    response = SendControllerHttpRequest(
        endpoint, "GET", endpoint.base_path + path + query, "",
        {{"Authorization", "Bearer " + *token}, {"Accept", "application/json"}},
        std::max(1, timeout_ms),
        ControllerHttpBufferPolicy{false, kMaxServiceBodyBytes + 1});
  } catch (const std::exception&) {
    throw PlaneCtxError("service_unavailable", Receipt(op, target, "error", 0));
  }
  if (response.body.size() > kMaxServiceBodyBytes) {
    throw PlaneCtxError("service_answer_too_large",
                        Receipt(op, target, "error", response.body.size()));
  }
  if (response.status_code != 200) {
    throw PlaneCtxError("service_status_" + std::to_string(response.status_code),
                        Receipt(op, target, "error", response.body.size()));
  }
  auto body = json::parse(response.body, nullptr, false);
  if (body.is_discarded()) {
    throw PlaneCtxError("service_invalid_json", Receipt(op, target, "error", response.body.size()));
  }
  return PlaneCtxReply{std::move(body), Receipt(op, target, "ok", response.body.size())};
}

PlaneCtxReply RunControllerOperation(const ControllerNodeNames& nodes,
                                     const PlaneKnowledgeTransport& send,
                                     const PlaneToolsScope& scope, const std::string& op,
                                     const json& args, int timeout_ms) {
  if (!args.is_object()) throw PlaneCtxError("invalid_arguments", Receipt(op, "", "error", 0));
  if (op == "http.get") return HttpGet(nodes, scope, op, args, timeout_ms);
  if (op == "service.get") return ServiceGet(scope, op, args, timeout_ms);
  const bool knowledge = scope.desired_state.knowledge && scope.desired_state.knowledge->enabled;
  if (!knowledge || !op.starts_with("knowledge.")) {
    throw PlaneCtxError("not_supported", Receipt(op, "", "error", 0));
  }
  auto call = scope;
  if (call.owner_scope.empty()) {
    call.owner_scope = KnowledgeOwnerIdentity::OwnerScopeOf(
        call.db_path, call.desired_state.plane_name, call.owner_kind, call.owner_user_id);
  }
  if (op == "knowledge.search") return KnowledgeSearch(send, call, op, args, timeout_ms);
  if (op == "knowledge.read") return KnowledgeRead(send, call, op, args, timeout_ms);
  if (op == "knowledge.put") return KnowledgePut(send, call, op, args, timeout_ms);
  if (op == "knowledge.get") return KnowledgeGet(send, call, op, args, timeout_ms);
  if (op == "knowledge.delete") return KnowledgeDelete(send, call, op, args, timeout_ms);
  throw PlaneCtxError("not_supported", Receipt(op, "", "error", 0));
}

PlaneKnowledgeTransport VaultTransport(const ControlSettings& settings) {
  return [&settings](const PlaneToolsScope& scope, const std::string& method,
                     const std::string& path, const json& body, int timeout_ms) {
    return SendThroughVaultService(settings, scope, method, path, body, timeout_ms);
  };
}

}  // namespace

void PurgePlaneSkillData(const ControlSettings& settings, const std::string& db_path,
                         const std::string& plane_name, PlaneKnowledgeTransport knowledge) {
  try {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto secret = store.LoadKnowledgeOwnerSecret();
    const auto state = store.LoadDesiredState(plane_name);
    if (!secret || !state || !state->knowledge) return;
    if (!knowledge) knowledge = VaultTransport(settings);
    PlaneToolsScope scope;
    scope.db_path = db_path;
    scope.desired_state = *state;
    const auto prefix = KnowledgeOwnerIdentity::SkillDataPlanePrefix(*secret, plane_name);
    std::string cursor;
    for (int page = 0; page < 1000; ++page) {
      json body{{"block_id_prefix", prefix},
                {"limit", 1000},
                {"reason", "plane_deleted"},
                {"purged_by", "naim-controller"}};
      if (!cursor.empty()) body["start_after"] = cursor;
      const auto response =
          knowledge(scope, "POST", "/v1/blocks/purge-prefix", body, 30000);
      const auto parsed = json::parse(response.body, nullptr, false);
      if (response.status_code != 200 || !parsed.is_object()) {
        throw std::runtime_error("Knowledge Vault answered HTTP " +
                                 std::to_string(response.status_code));
      }
      if (parsed.value("complete", true)) return;
      cursor = parsed.value("next_cursor", std::string{});
      if (cursor.empty()) return;
    }
  } catch (const std::exception& error) {
    std::cerr << "[naim-controller] skill data of deleted plane " << plane_name
              << " was not purged: " << error.what() << "\n";
  }
}

PlaneToolsBackends DefaultPlaneToolsBackends(const ControlSettings& settings,
                                             PlaneKnowledgeTransport knowledge) {
  if (!knowledge) knowledge = VaultTransport(settings);
  return PlaneToolsBackends{
      [&settings](const std::string& db_path, const std::string& plane, const json& request,
                  int timeout_ms) {
        auto response =
            RunPlaneSkill(settings.node_names, db_path, plane, request, timeout_ms);
        return PlaneToolsRunnerReply{response.status_code, std::move(response.body)};
      },
      [&settings, knowledge = std::move(knowledge)](
          const PlaneToolsScope& scope, const std::string& op, const json& args, int timeout_ms) {
        return RunControllerOperation(settings.node_names, knowledge, scope, op, args, timeout_ms);
      },
      nullptr, nullptr};
}

}  // namespace naim::controller

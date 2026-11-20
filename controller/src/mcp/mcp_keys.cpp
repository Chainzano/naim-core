#include "mcp/mcp_keys.h"
#include "auth/service_account_scopes.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <set>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;
std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
std::string Id() {
  return naim::ComputeSha256Hex(naim::RandomTokenBase64()).substr(0, 32);
}
Json PermissionsFromScopes(const Json &scopes) {
  const auto has = [&](const std::string &scope) {
    return !scope.empty() && scopes.is_array() &&
           std::find(scopes.begin(), scopes.end(), scope) != scopes.end();
  };
  Json permissions = Json::object();
  const auto modules = McpKeys::Modules();
  for (const auto &[module, label] : modules.items()) {
    (void)label;
    permissions[module] = {{"read", has(McpModuleReadScope(module))},
                           {"manage", has(McpModuleManageScope(module))}};
  }
  return permissions;
}
// Replaces the scopes that MCP module permissions control and keeps all
// other scopes of the key.
Json ScopesWithPermissions(const Json &scopes, const Json &permissions) {
  std::set<std::string> controlled, selected;
  const auto modules = McpKeys::Modules();
  for (const auto &[module, label] : modules.items()) {
    (void)label;
    controlled.insert(McpModuleReadScope(module));
    if (const auto manage = McpModuleManageScope(module); !manage.empty())
      controlled.insert(manage);
    const auto rights = permissions.value(module, Json::object());
    if (rights.value("read", false))
      selected.insert(McpModuleReadScope(module));
    if (rights.value("manage", false))
      selected.insert(McpModuleManageScope(module));
  }
  for (const auto &scope : scopes)
    if (scope.is_string() && !controlled.contains(scope.get<std::string>()))
      selected.insert(scope.get<std::string>());
  selected.erase("");
  return Json(selected);
}
Json Policy(const Json &value) {
  return {{"name", value.at("name")},
          {"model", value.at("model")},
          {"gpu_limit_hours", value.at("gpu_limit_hours")},
          {"model_delete", value.at("model_delete")}};
}
Json Key(sqlite3_stmt *row) {
  const auto policy = Json::parse(ToColumnText(row, 0), nullptr, false);
  const auto scopes = Json::parse(ToColumnText(row, 7), nullptr, false);
  Json value{{"id", ToColumnText(row, 1)},
             {"owner_user_id", sqlite3_column_int(row, 2)},
             {"created_at_unix", sqlite3_column_int64(row, 3)},
             {"last_used_at_unix", sqlite3_column_int64(row, 4)},
             {"revision", sqlite3_column_int(row, 5)},
             {"prefix", ToColumnText(row, 6)},
             {"scopes", scopes.is_array() ? scopes : Json::array()},
             {"expires_at_unix", sqlite3_column_int64(row, 8)},
             {"revoked", sqlite3_column_int(row, 9) != 0},
             {"enabled", sqlite3_column_int(row, 10) == 0},
             {"plane_name", ToColumnText(row, 11)},
             {"name", ToColumnText(row, 12)},
             {"model", ""},
             {"gpu_limit_hours", 0.0},
             {"model_delete", "none"}};
  if (policy.is_object())
    for (const auto *field :
         {"name", "model", "gpu_limit_hours", "model_delete"})
      if (policy.contains(field))
        value[field] = policy.at(field);
  value["permissions"] = PermissionsFromScopes(value.at("scopes"));
  return value;
}
void Validate(Json &value, const std::string &role) {
  for (const auto *field : {"name", "model"}) {
    const auto text = value.at(field).get<std::string>();
    // The model label is optional; keys for scripts and services have none.
    if ((text.empty() && std::string_view(field) == "name") ||
        text.size() > 200 ||
        std::any_of(text.begin(), text.end(),
                    [](unsigned char c) { return c < 32; }))
      throw std::invalid_argument("Enter a name and model without control "
                                  "characters (up to 200 bytes).");
  }
  if (!value.at("enabled").is_boolean() || !value.at("revoked").is_boolean())
    throw std::invalid_argument("Use true or false for key state.");
  const auto expiry = value.at("expires_at_unix").get<std::int64_t>();
  if (expiry < 0)
    throw std::invalid_argument("Select a future expiry or no expiry.");
  const auto hours = value.at("gpu_limit_hours").get<double>();
  if (!std::isfinite(hours) || hours < 0 || hours > 1000000)
    throw std::invalid_argument(
        "Use a GPU-hour limit from zero through 1000000.");
  const std::string deletion = value.at("model_delete");
  if (deletion != "none" && deletion != "training" && deletion != "all")
    throw std::invalid_argument(
        "Select no deletion, own training artifacts, or general deletion.");
  auto &permissions = value.at("permissions");
  if (!permissions.is_object())
    throw std::invalid_argument("Select module permissions.");
  const auto modules = McpKeys::Modules();
  for (const auto &[module, rights] : permissions.items()) {
    if (!modules.contains(module) || !rights.is_object())
      throw std::invalid_argument("Unknown MCP module.");
    for (const auto &[right, allowed] : rights.items()) {
      if ((right != "read" && right != "manage") || !allowed.is_boolean())
        throw std::invalid_argument(
            "Use read and manage switches for each module.");
      if (allowed == true && right == "manage" &&
          (module == "system" || module == "storage" || module == "events"))
        throw std::invalid_argument("This module has read operations only.");
      if (allowed == true && right == "manage" && role != "admin" &&
          !(module == "training" && role == "training_operator"))
        throw std::invalid_argument(
            "This permission exceeds the owner's NAIM role.");
    }
  }
  if (deletion == "all" && role != "admin")
    throw std::invalid_argument(
        "General model deletion needs an administrator.");
  if (deletion == "training" && role != "admin" && role != "training_operator")
    throw std::invalid_argument("Training cleanup needs a training operator.");
}
// A disabled owner has no role, so the keys of that owner stop working.
std::string OwnerRole(sqlite3 *db, int owner) {
  Statement q(db, "SELECT role FROM users WHERE id=?1 AND disabled=0");
  q.BindInt(1, owner);
  if (!q.StepRow())
    throw std::invalid_argument("The key owner is unavailable.");
  return ToColumnText(q.raw(), 0);
}
class Transaction {
public:
  explicit Transaction(sqlite3 *db) : db_(db) { Exec(db_, "BEGIN IMMEDIATE"); }
  ~Transaction() {
    if (!done_)
      sqlite3_exec(db_, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void Commit() {
    Exec(db_, "COMMIT");
    done_ = true;
  }

private:
  sqlite3 *db_;
  bool done_ = false;
};
constexpr auto SelectKey =
    "SELECT policy_json,id,COALESCE(owner_user_id,0),"
    "COALESCE(CAST(strftime('%s',created_at) AS INTEGER),0),"
    "COALESCE(CAST(strftime('%s',NULLIF(last_used_at,'')) AS INTEGER),0),"
    "revision,prefix,scopes_json,"
    "CASE WHEN expires_at>='9999' THEN 0 ELSE "
    "COALESCE(CAST(strftime('%s',expires_at) AS INTEGER),0) END,"
    "revoked_at<>'',disabled,plane_name,name FROM service_accounts ";
std::string ExpiresAt(int parameter) {
  const auto value = "?" + std::to_string(parameter);
  return "CASE WHEN " + value + "=0 THEN '9999-12-31 23:59:59' ELSE datetime(" +
         value + ",'unixepoch') END";
}
// Moves keys from the former MCP key table into the access key table. The
// secret hashes stay the same, so the existing secrets keep working.
void MigrateMcpKeyTable(sqlite3 *db) {
  if (!naim::sqlite_store_support::TableHasColumn(db, "mcp_api_keys", "id"))
    return;
  struct LegacyKey {
    std::string id, secret_hash, prefix, policy_json;
    int owner = 0, revision = 1;
    std::int64_t created = 0, last_used = 0;
  };
  std::vector<LegacyKey> keys;
  {
    Statement rows(db, "SELECT id,owner_user_id,secret_hash,prefix,"
                       "policy_json,revision,created_at_unix,"
                       "last_used_at_unix FROM mcp_api_keys");
    while (rows.StepRow())
      keys.push_back({ToColumnText(rows.raw(), 0), ToColumnText(rows.raw(), 2),
                      ToColumnText(rows.raw(), 3), ToColumnText(rows.raw(), 4),
                      sqlite3_column_int(rows.raw(), 1),
                      sqlite3_column_int(rows.raw(), 5),
                      sqlite3_column_int64(rows.raw(), 6),
                      sqlite3_column_int64(rows.raw(), 7)});
  }
  for (const auto &legacy : keys) {
    const auto policy = Json::parse(legacy.policy_json, nullptr, false);
    if (!policy.is_object())
      throw std::runtime_error("An MCP key has an unreadable policy.");
    const Json value{
        {"name", policy.value("name", std::string("MCP key"))},
        {"model", policy.value("model", std::string{})},
        {"gpu_limit_hours", policy.value("gpu_limit_hours", 0.0)},
        {"model_delete", policy.value("model_delete", std::string("none"))}};
    Statement insert(
        db, "INSERT INTO service_accounts(id,name,token_hash,owner_user_id,"
            "plane_name,scopes_json,expires_at,created_at,revoked_at,"
            "last_used_at,policy_json,revision,disabled,prefix) "
            "VALUES(?1,'key-'||?1,?2,?3,'',?4," +
                ExpiresAt(5) +
                ",datetime(?6,'unixepoch'),"
                "CASE WHEN ?7 THEN CURRENT_TIMESTAMP ELSE '' END,"
                "CASE WHEN ?8=0 THEN '' ELSE datetime(?8,'unixepoch') END,"
                "?9,?10,?11,?12)");
    insert.BindText(1, legacy.id);
    insert.BindText(2, legacy.secret_hash);
    insert.BindInt(3, legacy.owner);
    insert.BindText(
        4, ScopesWithPermissions(Json::array(),
                                 policy.value("permissions", Json::object()))
               .dump());
    insert.BindInt64(5, policy.value("expires_at_unix", std::int64_t{}));
    insert.BindInt64(6, legacy.created);
    insert.BindInt(7, policy.value("revoked", false) ? 1 : 0);
    insert.BindInt64(8, legacy.last_used);
    insert.BindText(9, value.dump());
    insert.BindInt(10, legacy.revision);
    insert.BindInt(11, policy.value("enabled", true) ? 0 : 1);
    insert.BindText(12, legacy.prefix);
    insert.StepDone();
  }
  Exec(db, "DROP TABLE mcp_api_keys");
}
} // namespace

void EnsureMcpSchema(sqlite3 *db) {
  // A savepoint also works when the caller already holds a transaction.
  Exec(db, "SAVEPOINT mcp_schema");
  try {
    naim::sqlite_store_support::EnsureAccessKeySchema(db);
    Exec(
        db,
        "CREATE TABLE IF NOT EXISTS mcp_run_origins("
        "run_id TEXT PRIMARY KEY,key_id TEXT NOT NULL,owner_user_id INTEGER "
        "NOT NULL);"
        "CREATE INDEX IF NOT EXISTS mcp_run_key ON mcp_run_origins(key_id);"
        "CREATE TABLE IF NOT EXISTS mcp_draft_owners("
        "draft_id TEXT PRIMARY KEY,key_id TEXT NOT NULL,owner_user_id INTEGER "
        "NOT NULL);"
        "CREATE TABLE IF NOT EXISTS mcp_audit("
        "id INTEGER PRIMARY KEY,key_id TEXT NOT NULL,operation TEXT NOT NULL,"
        "object_id TEXT NOT NULL,status INTEGER NOT NULL,at_unix INTEGER NOT "
        "NULL);"
        "CREATE INDEX IF NOT EXISTS mcp_audit_key ON mcp_audit(key_id,id);"
        "CREATE TABLE IF NOT EXISTS mcp_requests("
        "key_id TEXT NOT NULL,request_id TEXT NOT NULL,fingerprint TEXT NOT "
        "NULL,state TEXT NOT NULL,response_json TEXT,"
        "PRIMARY KEY(key_id,request_id));"
        "CREATE TABLE IF NOT EXISTS model_library_metadata("
        "model_id TEXT PRIMARY KEY,metadata_json TEXT NOT NULL,revision "
        "INTEGER NOT NULL DEFAULT 1);");
    MigrateMcpKeyTable(db);
    Exec(db, "RELEASE mcp_schema");
  } catch (...) {
    sqlite3_exec(db, "ROLLBACK TO mcp_schema; RELEASE mcp_schema", nullptr,
                 nullptr, nullptr);
    throw;
  }
}
McpKeys::McpKeys(const std::string &database) {
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(database.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("MCP key storage is unavailable.");
  }
  db_.reset(raw);
  sqlite3_busy_timeout(raw, 10000);
  EnsureMcpSchema(raw);
}
Json McpKeys::Modules() {
  return {{"system", "System and nodes"},      {"planes", "Planes"},
          {"models", "Model Library"},         {"training", "Training"},
          {"storage", "Storage and datasets"}, {"knowledge", "Knowledge Vault"},
          {"skills", "Skills Factory"},        {"events", "Jobs and events"}};
}
bool McpKeys::Allows(const Json &key, const std::string &module, bool manage) {
  if (!key.value("enabled", false) || key.value("revoked", true))
    return false;
  const auto expiry = key.value("expires_at_unix", std::int64_t{});
  if (expiry && expiry <= Now())
    return false;
  const auto rights =
      key.value("permissions", Json::object()).value(module, Json::object());
  return rights.value(manage ? "manage" : "read", false);
}
Json McpKeys::Usage(const std::string &id) {
  Statement exists(
      db_.get(),
      "SELECT 1 FROM sqlite_master WHERE name='training_gpu_leases'");
  std::int64_t used = 0, reserved = 0;
  if (exists.StepRow()) {
    Statement q(
        db_.get(),
        "SELECT COALESCE(SUM(CASE WHEN l.state='settled' THEN l.charged_gpu_ms "
        "WHEN l.state='active' THEN l.observed_gpu_ms ELSE 0 END),0),"
        "COALESCE(SUM(CASE WHEN l.state='queued' THEN l.maximum_gpu_ms "
        "WHEN l.state='active' THEN MAX(0,l.maximum_gpu_ms-l.observed_gpu_ms) "
        "ELSE 0 END),0) "
        "FROM training_gpu_leases l JOIN mcp_run_origins o ON "
        "o.run_id=l.run_id WHERE o.key_id=?1");
    q.BindText(1, id);
    q.StepRow();
    used = sqlite3_column_int64(q.raw(), 0);
    reserved = sqlite3_column_int64(q.raw(), 1);
  }
  return {{"used_gpu_ms", used}, {"reserved_gpu_ms", reserved}};
}
Json McpKeys::Read(const std::string &id) {
  Statement q(db_.get(), std::string(SelectKey) + "WHERE id=?1");
  q.BindText(1, id);
  if (!q.StepRow())
    throw std::out_of_range("MCP key not found.");
  auto value = Key(q.raw());
  value["usage"] = Usage(id);
  return value;
}
Json McpKeys::List(int owner, bool all) {
  Statement q(
      db_.get(),
      std::string(SelectKey) +
          (all ? "ORDER BY created_at DESC,id"
               : "WHERE owner_user_id=?1 ORDER BY created_at DESC,id"));
  if (!all)
    q.BindInt(1, owner);
  Json items = Json::array();
  while (q.StepRow()) {
    auto value = Key(q.raw());
    value["usage"] = Usage(value.at("id"));
    items.push_back(value);
  }
  return items;
}
Json McpKeys::Issue(int owner, const Json &input) {
  Json value{
      {"name", input.at("name")},
      {"model", input.at("model")},
      {"enabled", input.value("enabled", true)},
      {"revoked", false},
      {"expires_at_unix", input.value("expires_at_unix", std::int64_t{})},
      {"gpu_limit_hours", input.value("gpu_limit_hours", 0.0)},
      {"permissions", input.value("permissions", Json::object())},
      {"model_delete", input.value("model_delete", std::string("none"))}};
  Validate(value, OwnerRole(db_.get(), owner));
  if (value.at("expires_at_unix").get<std::int64_t>() &&
      value.at("expires_at_unix").get<std::int64_t>() <= Now())
    throw std::invalid_argument("Select a future expiry.");
  const auto id = Id(), secret = NewAccessKeySecret();
  Statement q(db_.get(),
              "INSERT INTO service_accounts(id,name,token_hash,owner_user_id,"
              "plane_name,scopes_json,expires_at,policy_json,disabled,prefix) "
              "VALUES(?1,'key-'||?1,?2,?3,'',?4," +
                  ExpiresAt(5) + ",?6,?7,?8)");
  q.BindText(1, id);
  q.BindText(2, naim::ComputeSha256Hex(secret));
  q.BindInt(3, owner);
  q.BindText(4, ScopesWithPermissions(Json::array(), value.at("permissions"))
                    .dump());
  q.BindInt64(5, value.at("expires_at_unix").get<std::int64_t>());
  q.BindText(6, Policy(value).dump());
  q.BindInt(7, value.at("enabled").get<bool>() ? 0 : 1);
  q.BindText(8, secret.substr(0, 14));
  q.StepDone();
  Audit(id, "key.issue", id, 201);
  return {{"key", Read(id)}, {"secret", secret}};
}
Json McpKeys::Update(const std::string &id, const Json &input) {
  Transaction transaction(db_.get());
  auto previous = Read(id), value = previous;
  if (input.at("revision") != previous.at("revision"))
    throw std::invalid_argument("The key changed. Reload before saving.");
  if (previous.at("revoked") == true)
    throw std::invalid_argument("A revoked key cannot be changed.");
  // Disabling or revoking only removes access. It must work after the owner
  // lost a role or the owner account was removed.
  bool only_removes_access = true;
  for (const auto &[field, item] : input.items()) {
    if (field == "revision")
      continue;
    if (field != "name" && field != "model" && field != "enabled" &&
        field != "expires_at_unix" && field != "gpu_limit_hours" &&
        field != "permissions" && field != "model_delete" && field != "revoked")
      throw std::invalid_argument("Unknown MCP key setting.");
    value[field] = item;
    if (!((field == "revoked" && item == true) ||
          (field == "enabled" && item == false)))
      only_removes_access = false;
  }
  if (!only_removes_access)
    Validate(value, OwnerRole(db_.get(), previous.at("owner_user_id")));
  if (input.contains("expires_at_unix") &&
      input.at("expires_at_unix") != previous.at("expires_at_unix") &&
      value.at("expires_at_unix").get<std::int64_t>() &&
      value.at("expires_at_unix").get<std::int64_t>() <= Now())
    throw std::invalid_argument("Select a future expiry.");
  const auto usage = Usage(id);
  if (value.at("gpu_limit_hours") != previous.at("gpu_limit_hours") &&
      std::ceil(value.at("gpu_limit_hours").get<double>() * 3600000) <
          usage.at("used_gpu_ms").get<std::int64_t>() +
              usage.at("reserved_gpu_ms").get<std::int64_t>())
    throw std::invalid_argument(
        "The limit must cover used and reserved GPU time.");
  Statement q(db_.get(),
              "UPDATE service_accounts SET policy_json=?2,scopes_json=?3,"
              "disabled=?4,expires_at=" +
                  ExpiresAt(5) +
                  ",revoked_at=CASE WHEN ?6 AND revoked_at='' THEN "
                  "CURRENT_TIMESTAMP ELSE revoked_at END,"
                  "revision=revision+1 WHERE id=?1 AND revision=?7");
  q.BindText(1, id);
  q.BindText(2, Policy(value).dump());
  q.BindText(3, ScopesWithPermissions(previous.at("scopes"),
                                      value.at("permissions"))
                    .dump());
  q.BindInt(4, value.at("enabled").get<bool>() ? 0 : 1);
  q.BindInt64(5, value.at("expires_at_unix").get<std::int64_t>());
  q.BindInt(6, value.at("revoked").get<bool>() ? 1 : 0);
  q.BindInt(7, previous.at("revision"));
  q.StepDone();
  if (sqlite3_changes(db_.get()) != 1)
    throw std::invalid_argument("The key changed. Reload before saving.");
  Audit(id, "key.update", id, 200);
  transaction.Commit();
  return Read(id);
}
Json McpKeys::Rotate(const std::string &id) {
  const auto key = Read(id);
  if (key.at("revoked") == true)
    throw std::invalid_argument("A revoked key cannot be rotated.");
  const auto secret = NewAccessKeySecret();
  Statement q(db_.get(),
              "UPDATE service_accounts SET token_hash=?2,prefix=?3,"
              "rotated_at=CURRENT_TIMESTAMP,revision=revision+1 WHERE id=?1");
  q.BindText(1, id);
  q.BindText(2, naim::ComputeSha256Hex(secret));
  q.BindText(3, secret.substr(0, 14));
  q.StepDone();
  Audit(id, "key.rotate", id, 200);
  return {{"key", Read(id)}, {"secret", secret}};
}
Json McpKeys::Authenticate(const std::string &secret) {
  if (!IsAccessKeyToken(secret) || secret.size() > 256)
    throw McpKeyAuthenticationError("A valid NAIM access key is required.");
  Statement q(db_.get(), std::string(SelectKey) + "WHERE token_hash=?1");
  q.BindText(1, naim::ComputeSha256Hex(secret));
  if (!q.StepRow())
    throw McpKeyAuthenticationError("A valid NAIM access key is required.");
  auto key = Key(q.raw());
  sqlite3_reset(q.raw());
  const auto expiry = key.value("expires_at_unix", std::int64_t{});
  if (!key.at("enabled").get<bool>() || key.at("revoked").get<bool>() ||
      (expiry && expiry <= Now()))
    throw McpKeyAuthenticationError(
        "This access key is disabled, expired or revoked.");
  // A key bound to one plane is for that plane's API only.
  if (!key.at("plane_name").get<std::string>().empty())
    throw McpKeyAuthenticationError(
        "This access key is limited to one plane.");
  try {
    key["owner_role"] = OwnerRole(db_.get(), key.at("owner_user_id"));
  } catch (const std::invalid_argument &) {
    throw McpKeyAuthenticationError("The access key owner is unavailable.");
  }
  Statement touch(db_.get(), "UPDATE service_accounts SET "
                             "last_used_at=CURRENT_TIMESTAMP WHERE id=?1");
  touch.BindText(1, key.at("id"));
  touch.StepDone();
  key["usage"] = Usage(key.at("id"));
  return key;
}
void McpKeys::Audit(const std::string &id, const std::string &operation,
                    const std::string &object, int status) {
  Statement q(
      db_.get(),
      "INSERT INTO mcp_audit(key_id,operation,object_id,status,at_unix) "
      "VALUES(?1,?2,?3,?4,?5)");
  q.BindText(1, id);
  q.BindText(2, operation);
  q.BindText(3, object.substr(0, 200));
  q.BindInt(4, status);
  q.BindInt64(5, Now());
  q.StepDone();
}
Json McpKeys::AuditList(const std::string &id, int limit) {
  Statement q(db_.get(), "SELECT id,operation,object_id,status,at_unix FROM "
                         "mcp_audit WHERE key_id=?1 ORDER BY id DESC LIMIT ?2");
  q.BindText(1, id);
  q.BindInt(2, std::clamp(limit, 1, 100));
  Json items = Json::array();
  while (q.StepRow())
    items.push_back({{"id", sqlite3_column_int64(q.raw(), 0)},
                     {"operation", ToColumnText(q.raw(), 1)},
                     {"object_id", ToColumnText(q.raw(), 2)},
                     {"status", sqlite3_column_int(q.raw(), 3)},
                     {"at_unix", sqlite3_column_int64(q.raw(), 4)}});
  return items;
}
Json McpKeys::ClaimRequest(const std::string &key, const std::string &id,
                           const std::string &fingerprint) {
  Statement insert(
      db_.get(),
      "INSERT OR IGNORE INTO mcp_requests(key_id,request_id,fingerprint,state) "
      "VALUES(?1,?2,?3,'pending')");
  insert.BindText(1, key);
  insert.BindText(2, id);
  insert.BindText(3, fingerprint);
  insert.StepDone();
  if (sqlite3_changes(db_.get()) == 1)
    return {{"state", "claimed"}};
  Statement previous(db_.get(),
                     "SELECT fingerprint,state,response_json FROM mcp_requests "
                     "WHERE key_id=?1 AND request_id=?2");
  previous.BindText(1, key);
  previous.BindText(2, id);
  if (!previous.StepRow())
    throw std::runtime_error("The MCP request record is unavailable.");
  if (ToColumnText(previous.raw(), 0) != fingerprint)
    throw std::invalid_argument(
        "This request_id already identifies a different change.");
  if (ToColumnText(previous.raw(), 1) == "completed")
    return {{"state", "completed"},
            {"response", Json::parse(ToColumnText(previous.raw(), 2))}};
  return {{"state", "pending"}};
}
void McpKeys::FinishRequest(const std::string &key, const std::string &id,
                            const Json &response) {
  Statement q(db_.get(),
              "UPDATE mcp_requests SET state='completed',response_json=?3 "
              "WHERE key_id=?1 AND request_id=?2");
  q.BindText(1, key);
  q.BindText(2, id);
  q.BindText(3, response.dump());
  q.StepDone();
}
void McpKeys::ReleaseRequest(const std::string &key, const std::string &id) {
  Statement q(db_.get(), "DELETE FROM mcp_requests WHERE key_id=?1 AND "
                         "request_id=?2 AND state='pending'");
  q.BindText(1, key);
  q.BindText(2, id);
  q.StepDone();
}
void McpKeys::OwnDraft(const std::string &id, const std::string &key,
                       int owner) {
  Statement q(
      db_.get(),
      "INSERT OR IGNORE INTO mcp_draft_owners(draft_id,key_id,owner_user_id) "
      "VALUES(?1,?2,?3)");
  q.BindText(1, id);
  q.BindText(2, key);
  q.BindInt(3, owner);
  q.StepDone();
}
bool McpKeys::OwnsDraft(const std::string &id, int owner) {
  Statement q(
      db_.get(),
      "SELECT 1 FROM mcp_draft_owners WHERE draft_id=?1 AND owner_user_id=?2");
  q.BindText(1, id);
  q.BindInt(2, owner);
  return q.StepRow();
}
bool McpKeys::CanTrainRun(const std::string &id) {
  Statement q(db_.get(),
              "SELECT o.key_id,k.id,u.role FROM mcp_run_origins o "
              "LEFT JOIN service_accounts k ON k.id=o.key_id "
              "LEFT JOIN users u ON u.id=o.owner_user_id WHERE o.run_id=?1");
  q.BindText(1, id);
  if (!q.StepRow())
    return true;
  if (sqlite3_column_type(q.raw(), 1) == SQLITE_NULL ||
      sqlite3_column_type(q.raw(), 2) == SQLITE_NULL)
    return false;
  const auto key = Read(ToColumnText(q.raw(), 0));
  const auto role = ToColumnText(q.raw(), 2);
  return Allows(key, "training", true) &&
         (role == "admin" || role == "training_operator");
}
void CheckMcpGpuReservation(sqlite3 *db, const std::string &run,
                            std::int64_t additional) {
  Statement origin(db, "SELECT key_id FROM mcp_run_origins WHERE run_id=?1");
  origin.BindText(1, run);
  if (!origin.StepRow())
    return;
  Statement key(db, std::string(SelectKey) +
                        "WHERE id=(SELECT key_id FROM mcp_run_origins "
                        "WHERE run_id=?1)");
  key.BindText(1, run);
  if (!key.StepRow())
    throw std::invalid_argument(
        "The originating MCP key or owner is unavailable.");
  const auto value = Key(key.raw());
  std::string role;
  try {
    role = OwnerRole(db, value.at("owner_user_id"));
  } catch (const std::invalid_argument &) {
    throw std::invalid_argument(
        "The originating MCP key or owner is unavailable.");
  }
  if (!McpKeys::Allows(value, "training", true) ||
      (role != "admin" && role != "training_operator"))
    throw std::invalid_argument(
        "The originating MCP key no longer permits training.");
  Statement sum(
      db,
      "SELECT COALESCE(SUM(CASE WHEN l.state='settled' THEN l.charged_gpu_ms "
      "WHEN l.state IN('queued','active') THEN "
      "MAX(l.maximum_gpu_ms,l.observed_gpu_ms) ELSE 0 END),0) "
      "FROM training_gpu_leases l JOIN mcp_run_origins o ON o.run_id=l.run_id "
      "WHERE o.key_id=?1");
  sum.BindText(1, value.at("id").get<std::string>());
  sum.StepRow();
  const auto total = sqlite3_column_int64(sum.raw(), 0);
  const auto limit = static_cast<std::int64_t>(
      std::ceil(value.at("gpu_limit_hours").get<double>() * 3600000));
  if (additional > limit - total)
    throw std::invalid_argument("The MCP key GPU-hour allowance is exhausted.");
}
} // namespace naim::controller

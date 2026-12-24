#include "naim/control/delegation/task_delegation.h"

#include "naim/planning/node_freshness.h"
#include "naim/planning/node_snapshot_exchange.h"
#include "task_message_binding.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <limits>
#include <set>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;
constexpr auto Protocol = "naim-task-delegation-v1";
constexpr std::size_t Maximum = 4 * 1024 * 1024;
constexpr std::int64_t Window = 60000;
constexpr std::int64_t Day = 24 * 60 * 60 * 1000;

[[noreturn]] void Fail(const std::string &code, const std::string &message) {
  throw TaskDelegationError(code, message);
}
std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
void Text(const std::string &value, std::size_t maximum = 128) {
  if (value.empty() || value.size() > maximum ||
      std::any_of(value.begin(), value.end(), [](unsigned char ch) {
        return !((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                 (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
                 ch == '.' || ch == ':');
      }))
    Fail("invalid_identifier", "Use a bounded task identifier.");
}
void Fingerprint(const std::string &value) {
  if (value.size() != 64 ||
      value.find_first_not_of("0123456789abcdef") != std::string::npos)
    Fail("invalid_identity", "Use a controller key fingerprint.");
}
bool Allowed(const Json &policy, const char *direction,
             const std::string &operation) {
  const auto &list = policy.at(direction);
  return std::find(list.begin(), list.end(), operation) != list.end();
}
std::string Digest(const Json &task) {
  return naim::ComputeSha256Hex(task.dump());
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
} // namespace

TaskDelegationError::TaskDelegationError(std::string code,
                                         const std::string &message)
    : std::runtime_error(message), code_(std::move(code)) {}

TaskDelegation::TaskDelegation(const std::string &database, Adapter adapter,
                               Exchange exchange, Clock clock,
                               naim::NodeLoadRegistry *peer_loads)
    : adapter_(std::move(adapter)),
      exchange_(std::move(exchange)),
      clock_(clock ? std::move(clock) : Clock(Now)),
      peer_loads_(peer_loads) {
  if (database != ":memory:" && std::filesystem::exists(database)) {
    if (!std::filesystem::is_regular_file(
            std::filesystem::symlink_status(database)) ||
        std::filesystem::hard_link_count(database) != 1)
      Fail("storage_unavailable", "Use a private regular task database file.");
  }
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(database.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    Fail("storage_unavailable", "Cannot open task delegation storage.");
  }
  db_.reset(raw);
  if (database != ":memory:")
    std::filesystem::permissions(database,
                                 std::filesystem::perms::owner_read |
                                     std::filesystem::perms::owner_write,
                                 std::filesystem::perm_options::replace);
  sqlite3_busy_timeout(db_.get(), 5000);
  Exec(
      db_.get(),
      "PRAGMA locking_mode=EXCLUSIVE;"
      "PRAGMA secure_delete=ON;"
      "PRAGMA foreign_keys=ON;"
      "CREATE TABLE IF NOT EXISTS identity(private_key TEXT NOT NULL);"
      "CREATE TABLE IF NOT EXISTS peers(fingerprint TEXT PRIMARY KEY,"
      "approval TEXT NOT NULL,active INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS nonces(peer TEXT NOT NULL,nonce TEXT NOT "
      "NULL,expires INTEGER NOT NULL,PRIMARY KEY(peer,nonce));"
      "CREATE INDEX IF NOT EXISTS nonce_expiry ON nonces(expires);"
      "CREATE TABLE IF NOT EXISTS reconciliation_audit(peer TEXT NOT NULL,"
      "id TEXT NOT NULL,actor TEXT NOT NULL,at_ms INTEGER NOT NULL);"
      "CREATE TABLE IF NOT EXISTS tasks(peer TEXT NOT NULL,id TEXT NOT NULL,"
      "digest TEXT NOT NULL,request TEXT NOT NULL,capability TEXT NOT NULL,"
      "phase TEXT NOT NULL,result TEXT NOT NULL DEFAULT '{}',"
      "cancelled INTEGER NOT NULL DEFAULT 0,deadline INTEGER NOT NULL,"
      "reservation_deadline INTEGER NOT NULL,sequence INTEGER NOT NULL DEFAULT "
      "0,updated INTEGER NOT NULL,requester_user_id INTEGER NOT NULL DEFAULT "
      "0,PRIMARY KEY(peer,id));"
      "CREATE TABLE IF NOT EXISTS events(peer TEXT NOT NULL,id TEXT NOT NULL,"
      "sequence INTEGER NOT NULL,payload TEXT NOT NULL,"
      "PRIMARY KEY(peer,id,sequence),FOREIGN KEY(peer,id) REFERENCES "
      "tasks(peer,id) ON DELETE CASCADE);"
      "CREATE TABLE IF NOT EXISTS outbound(owner TEXT NOT NULL,id TEXT NOT "
      "NULL,digest TEXT NOT NULL,peer TEXT NOT NULL,operation TEXT NOT NULL "
      "DEFAULT '',state TEXT NOT NULL,updated INTEGER NOT NULL,cancelled "
      "INTEGER NOT NULL DEFAULT 0,PRIMARY KEY(owner,id));");
  naim::sqlite_store_support::EnsureColumn(
      db_.get(), "tasks", "requester_user_id", "requester_user_id INTEGER NOT NULL DEFAULT 0");
  // Journals created before the journal listed operations keep working.
  naim::sqlite_store_support::EnsureColumn(
      db_.get(), "outbound", "operation", "operation TEXT NOT NULL DEFAULT ''");
  // A restart must not re-run work with an unknown external side effect.
  // Interrupted reservations remain charged until explicit reconciliation.
  Exec(db_.get(), "UPDATE tasks SET phase='interrupted',cancelled=1 "
                  "WHERE phase='running';");
  Exec(db_.get(),
       "UPDATE outbound SET state=json_set(state,'$.phase','failed') "
       "WHERE peer='' AND json_extract(state,'$.phase')='dispatching';");
  (void)Identity();
}

TaskDelegation::~TaskDelegation() { Shutdown(); }

void TaskDelegation::Shutdown() {
  stopping_ = true;
  // Join before releasing storage and callbacks captured by active workers.
  for (auto &worker : workers_)
    if (worker.thread.joinable())
      worker.thread.join();
}

void TaskDelegation::SetLeaderPairingResolver(
    std::function<Json(const Json &)> resolver) {
  std::lock_guard lock(mutex_);
  leader_pairing_resolver_ = std::move(resolver);
}

std::string TaskDelegation::PrivateKey() {
  Statement query(db_.get(), "SELECT private_key FROM identity LIMIT 1");
  if (query.StepRow())
    return ToColumnText(query.raw(), 0);
  const auto key = naim::GenerateSigningKeypair();
  Statement save(db_.get(), "INSERT INTO identity VALUES(?1)");
  save.BindText(1, key.private_key_base64);
  save.StepDone();
  return key.private_key_base64;
}

TaskDelegation::Json TaskDelegation::Identity() {
  std::lock_guard lock(mutex_);
  const auto key = naim::DerivePublicKeyBase64(PrivateKey());
  return {{"protocol", Protocol},
          {"public_key_base64", key},
          {"fingerprint", naim::ComputeKeyFingerprintHex(key)}};
}

TaskDelegation::Json TaskDelegation::Approve(const Json &approval) {
  std::lock_guard lock(mutex_);
  const auto identity = approval.at("identity");
  if (!identity.is_object() || identity.size() != 3)
    Fail("invalid_identity", "Use the controller public identity fields only.");
  const auto fingerprint = identity.at("fingerprint").get<std::string>();
  Fingerprint(fingerprint);
  if (identity.at("protocol") != Protocol ||
      naim::DecodeBytesBase64(identity.at("public_key_base64")).size() != 32 ||
      naim::ComputeKeyFingerprintHex(identity.at("public_key_base64")) !=
          fingerprint ||
      Identity().at("fingerprint") == fingerprint)
    Fail("invalid_identity", "Approve a distinct controller signing key.");
  const auto endpoint = approval.at("endpoint").get<std::string>();
  if (endpoint.empty() || endpoint.size() > 2048 ||
      std::any_of(endpoint.begin(), endpoint.end(),
                  [](unsigned char ch) { return ch <= 32 || ch == 127; }))
    Fail("invalid_endpoint", "Use a bounded approved controller endpoint.");
  const auto policy = approval.at("policy");
  for (const auto *field : {"send_operations", "receive_operations"}) {
    if (!policy.at(field).is_array() || policy.at(field).size() > 128)
      Fail("invalid_policy", "Approve a bounded operation list.");
    std::set<std::string> distinct;
    for (const auto &operation : policy.at(field)) {
      const auto name = operation.get<std::string>();
      Text(name);
      if (!distinct.insert(name).second)
        Fail("invalid_policy", "Approve each operation once.");
    }
  }
  const auto limit = policy.at("max_concurrent").get<int>();
  const auto duration = policy.at("max_duration_ms").get<std::int64_t>();
  if (limit < 1 || limit > 32 || duration < 1000 || duration > Day)
    Fail("invalid_policy", "Set bounded task concurrency and duration.");
  Json checked = {{"identity", identity},
                  {"endpoint", endpoint},
                  {"policy",
                   {{"send_operations", policy.at("send_operations")},
                    {"receive_operations", policy.at("receive_operations")},
                    {"max_concurrent", limit},
                    {"max_duration_ms", duration}}}};
  Statement count(db_.get(), "SELECT COUNT(*) FROM peers");
  count.StepRow();
  if (sqlite3_column_int(count.raw(), 0) >= 128) {
    Statement existing(db_.get(), "SELECT 1 FROM peers WHERE fingerprint=?1");
    existing.BindText(1, fingerprint);
    if (!existing.StepRow())
      Fail("peer_limit", "The task peer registry is full.");
  }
  Statement save(db_.get(),
                 "INSERT INTO peers VALUES(?1,?2,1) ON CONFLICT(fingerprint) "
                 "DO UPDATE SET approval=excluded.approval,active=1");
  save.BindText(1, fingerprint);
  save.BindText(2, checked.dump());
  save.StepDone();
  return checked;
}

TaskDelegation::Json TaskDelegation::Peers() {
  std::lock_guard lock(mutex_);
  Statement query(db_.get(),
                  "SELECT approval,active FROM peers ORDER BY fingerprint");
  Json result = Json::array();
  while (query.StepRow())
    result.push_back({{"approval", Json::parse(ToColumnText(query.raw(), 0))},
                      {"active", sqlite3_column_int(query.raw(), 1) == 1}});
  return result;
}

TaskDelegation::Json TaskDelegation::Peer(const std::string &fingerprint) {
  Fingerprint(fingerprint);
  Statement query(db_.get(), "SELECT approval FROM peers WHERE fingerprint=?1 "
                             "AND active=1");
  query.BindText(1, fingerprint);
  if (!query.StepRow())
    Fail("peer_not_approved", "The controller is not approved or was revoked.");
  return Json::parse(ToColumnText(query.raw(), 0));
}

void TaskDelegation::Revoke(const std::string &fingerprint) {
  std::lock_guard lock(mutex_);
  Fingerprint(fingerprint);
  Statement update(db_.get(), "UPDATE peers SET active=0 WHERE fingerprint=?1");
  update.BindText(1, fingerprint);
  update.StepDone();
  Statement cancel(db_.get(),
                   "UPDATE tasks SET cancelled=1 WHERE peer=?1 AND phase IN "
                   "('running','reserved')");
  cancel.BindText(1, fingerprint);
  cancel.StepDone();
}

TaskDelegation::Json TaskDelegation::Seal(const std::string &fingerprint,
                                          const Json &payload,
                                          const std::string &request_nonce) {
  std::lock_guard lock(mutex_);
  if (!payload.is_object() || payload.dump().size() > Maximum)
    Fail("message_too_large", "Use a bounded task message.");
  const auto peer = Peer(fingerprint);
  Json envelope = {{"protocol", Protocol},
                   {"from", Identity().at("fingerprint")},
                   {"to", fingerprint},
                   {"nonce", naim::RandomTokenBase64(24)}};
  // Seal the same routing fields that the connector forwards unchanged.
  Json message = envelope;
  message["issued_at_ms"] = clock_();
  message["request_nonce"] = request_nonce;
  message["payload"] = payload;
  envelope["ciphertext"] = naim::SealForSigningPublicKeyBase64(
      message.dump(), peer.at("identity").at("public_key_base64"));
  envelope["signature"] =
      naim::SignDetachedBase64(envelope.dump(), PrivateKey());
  return envelope;
}

TaskDelegation::Json TaskDelegation::Open(const Json &envelope,
                                          const std::string &request_nonce) {
  std::lock_guard lock(mutex_);
  if (!envelope.is_object() || envelope.size() != 6 ||
      envelope.dump().size() > 6 * 1024 * 1024 ||
      envelope.at("protocol") != Protocol ||
      envelope.at("to") != Identity().at("fingerprint"))
    Fail("invalid_envelope", "The task message has a wrong destination.");
  const auto peer = Peer(envelope.at("from"));
  const auto nonce = envelope.at("nonce").get<std::string>();
  if (naim::DecodeBytesBase64(nonce).size() != 24)
    Fail("invalid_envelope", "The task message nonce is invalid.");
  auto signed_message = envelope;
  signed_message.erase("signature");
  if (!naim::VerifyDetachedBase64(signed_message.dump(),
                                  envelope.at("signature"),
                                  peer.at("identity").at("public_key_base64")))
    Fail("invalid_signature", "The task message signature is invalid.");
  const auto message = Json::parse(naim::OpenSealedWithSigningPrivateKeyBase64(
      envelope.at("ciphertext"), PrivateKey()));
  if (!MatchesTaskEnvelope(message, envelope))
    Fail("invalid_envelope", "The task message does not match its envelope.");
  const auto now = clock_();
  if (!message.at("issued_at_ms").is_number_integer() ||
      message.at("issued_at_ms") < now - Window ||
      message.at("issued_at_ms") > now + Window ||
      message.at("request_nonce") != request_nonce ||
      !message.at("payload").is_object())
    Fail("expired_envelope", "The task message is stale or mismatched.");
  Transaction transaction(db_.get());
  Statement prune(db_.get(), "DELETE FROM nonces WHERE expires<?1");
  prune.BindInt64(1, now);
  prune.StepDone();
  Statement count(db_.get(), "SELECT COUNT(*) FROM nonces WHERE peer=?1");
  count.BindText(1, envelope.at("from"));
  count.StepRow();
  if (sqlite3_column_int(count.raw(), 0) >= 4096)
    Fail("rate_limited", "The controller has too many recent task messages.");
  Statement save(db_.get(), "INSERT OR IGNORE INTO nonces VALUES(?1,?2,?3)");
  save.BindText(1, envelope.at("from"));
  save.BindText(2, nonce);
  save.BindInt64(3, now + 2 * Window);
  save.StepDone();
  if (sqlite3_changes(db_.get()) != 1)
    Fail("replayed_envelope", "The task message was already used.");
  transaction.Commit();
  return {{"peer", peer}, {"payload", message.at("payload")}, {"nonce", nonce}};
}

TaskDelegation::Json TaskDelegation::PlanningPeer(const std::string &endpoint) {
  Json match;
  for (const auto &entry : Peers()) {
    const auto &approval = entry.at("approval");
    if (entry.at("active") != true || approval.at("endpoint") != endpoint)
      continue;
    if (!match.is_null())
      Fail("ambiguous_peer", "Use a unique controller endpoint.");
    match = approval;
  }
  if (match.is_null())
    Fail("peer_not_approved", "Use an approved controller endpoint.");
  return match;
}

TaskDelegation::Json TaskDelegation::OpenPlanningMessage(
    const Json &envelope, const std::string &path, const std::string &request_nonce) {
  auto opened = Open(envelope, request_nonce);
  const auto &payload = opened.at("payload");
  if (payload.at("planning_route") != path || !payload.at("body").is_object() ||
      PlanningPeer(opened.at("peer").at("endpoint")) != opened.at("peer"))
    Fail("invalid_envelope", "The planning route or peer does not match.");
  return opened;
}

TaskDelegation::Json TaskDelegation::Receive(const Json &envelope) {
  const auto opened = Open(envelope);
  Json result;
  try {
    result = Handle(envelope.at("from"), opened.at("peer").at("policy"),
                    opened.at("payload"));
  } catch (const TaskDelegationError &error) {
    result = {{"error", {{"code", error.code()}, {"message", error.what()}}}};
  } catch (const Json::exception &) {
    result = {{"error",
               {{"code", "invalid_task"},
                {"message", "The task message has invalid fields."}}}};
  }
  return Seal(envelope.at("from"), result, opened.at("nonce"));
}

TaskDelegation::Json TaskDelegation::Call(const std::string &fingerprint,
                                          const Json &payload) {
  const auto envelope = Seal(fingerprint, payload);
  Json peer;
  {
    std::lock_guard lock(mutex_);
    peer = Peer(fingerprint);
  }
  const auto response = exchange_(peer.at("endpoint"), envelope);
  if (response.at("from") != fingerprint)
    Fail("wrong_peer", "The task response came from another controller.");
  return Open(response, envelope.at("nonce")).at("payload");
}

TaskDelegation::Json TaskDelegation::ValidateTask(const Json &request,
                                                  std::int64_t now) {
  if (!request.is_object() || request.size() != 5 ||
      request.dump().size() > Maximum || !request.at("input").is_object() ||
      !request.at("requirements").is_object() ||
      !request.at("deadline_ms").is_number_integer())
    Fail("invalid_task", "Use the typed bounded task contract.");
  Text(request.at("id"));
  Text(request.at("operation"));
  const auto deadline = request.at("deadline_ms").get<std::int64_t>();
  if (deadline <= now || deadline > now + Day)
    Fail("invalid_deadline", "Set a task deadline within the next day.");
  const auto requirements = request.at("requirements");
  static const std::set<std::string> fields = {"backend", "platform", "model",
                                               "memory_bytes", "runtime"};
  for (const auto &[key, value] : requirements.items()) {
    if (!fields.contains(key))
      Fail("invalid_requirements", "The task requirement is not supported.");
    if (key == "memory_bytes") {
      if (!value.is_number_integer() || value < 0 || value > (1LL << 50))
        Fail("invalid_requirements", "Use a bounded memory requirement.");
    } else {
      const auto text = value.get<std::string>();
      if (text.empty() || text.size() > 256 ||
          std::any_of(text.begin(), text.end(),
                      [](unsigned char ch) { return ch < 32 || ch == 127; }))
        Fail("invalid_requirements", "Use a bounded runtime requirement.");
    }
  }
  if (requirements.contains("backend") && requirements.at("backend") != "cpu" &&
      requirements.at("backend") != "cuda" &&
      requirements.at("backend") != "rocm" &&
      requirements.at("backend") != "vulkan")
    Fail("invalid_backend", "Choose CPU, CUDA, ROCm or Vulkan.");
  if (requirements.value("backend", std::string{}) == "vulkan" &&
      !request.at("operation").get<std::string>().starts_with("llm."))
    Fail("unsupported_backend", "Vulkan supports LLM inference only.");
  return request;
}

bool TaskDelegation::Fits(const Json &task, const Json &capability) {
  if (task.at("operation") != capability.at("operation") ||
      (!capability.at("ready").get<bool>() &&
       !capability.value("prepare_allowed", false)))
    return false;
  for (const auto &[key, value] : task.at("requirements").items()) {
    if (key == "memory_bytes") {
      if (value.get<std::int64_t>() >
          capability.value("available_memory_bytes", std::int64_t{0}))
        return false;
    } else if (!capability.contains(key) || capability.at(key) != value) {
      return false;
    }
  }
  return capability.value("available_slots", 0) > 0;
}

bool TaskDelegation::LocalUserPermits(int user_id, const Json &capability) const {
  return user_id > 0 && adapter_.permits && adapter_.permits(user_id, capability);
}

TaskDelegation::Json TaskDelegation::Reserve(const std::string &peer,
                                             const Json &policy,
                                             const Json &task,
                                             int requester_user_id) {
  std::lock_guard lock(mutex_);
  ValidateTask(task, clock_());
  const std::string id = task.at("id");
  const std::string operation = task.at("operation");
  if (peer != "local" &&
      (!Allowed(policy, "receive_operations", operation) ||
       task.at("deadline_ms").get<std::int64_t>() - clock_() >
           policy.at("max_duration_ms").get<std::int64_t>()))
    Fail("operation_denied", "This peer cannot execute that task.");
  Transaction transaction(db_.get());
  Statement expired(db_.get(),
                    "UPDATE tasks SET phase='failed',cancelled=1 WHERE "
                    "phase='reserved' AND reservation_deadline<?1");
  expired.BindInt64(1, clock_());
  expired.StepDone();
  Statement existing(db_.get(),
                     "SELECT digest FROM tasks WHERE peer=?1 AND id=?2");
  existing.BindText(1, peer);
  existing.BindText(2, id);
  if (existing.StepRow()) {
    if (ToColumnText(existing.raw(), 0) != Digest(task))
      Fail("task_conflict", "The task ID already has different input.");
    transaction.Commit();
    return State(peer, id, 0);
  }
  // Bounded history also bounds scans and the number of retained thread
  // handles.
  Statement prune(
      db_.get(),
      "DELETE FROM tasks WHERE rowid IN (SELECT rowid FROM tasks "
      "WHERE peer=?1 AND phase IN ('completed','failed','cancelled') "
      "ORDER BY updated DESC LIMIT -1 OFFSET 256)");
  prune.BindText(1, peer);
  prune.StepDone();
  Exec(db_.get(), "DELETE FROM tasks WHERE rowid IN (SELECT rowid FROM tasks "
                  "WHERE phase IN ('completed','failed','cancelled') "
                  "ORDER BY updated DESC LIMIT -1 OFFSET 128)");
  Statement active(db_.get(), "SELECT capability FROM tasks WHERE phase IN "
                              "('reserved','running','interrupted')");
  std::vector<Json> occupied;
  while (active.StepRow())
    occupied.push_back(Json::parse(ToColumnText(active.raw(), 0)));
  Statement count(db_.get(),
                  "SELECT COUNT(*) FROM tasks WHERE peer=?1 AND phase IN "
                  "('reserved','running','interrupted')");
  count.BindText(1, peer);
  count.StepRow();
  if (occupied.size() >= 32 ||
      sqlite3_column_int(count.raw(), 0) >=
          (peer == "local" ? 32 : policy.at("max_concurrent").get<int>()))
    Fail("no_capacity", "No task execution slot is available.");
  Json selected;
  for (const auto &capability : adapter_.capabilities(operation)) {
    if (!Fits(task, capability) ||
        (peer == "local" && !LocalUserPermits(requester_user_id, capability)))
      continue;
    const auto runtime = capability.at("runtime").get<std::string>();
    const auto used =
        std::count_if(occupied.begin(), occupied.end(), [&](const Json &entry) {
          return entry.at("runtime") == runtime;
        });
    std::int64_t reserved_memory = 0;
    for (const auto &entry : occupied)
      if (entry.at("runtime") == runtime)
        reserved_memory +=
            entry.value("reserved_memory_bytes", std::int64_t{0});
    const auto required_memory =
        task.at("requirements").value("memory_bytes", std::int64_t{0});
    if (used < capability.at("available_slots").get<int>() &&
        required_memory <=
            capability.value("available_memory_bytes", std::int64_t{0}) -
                reserved_memory) {
      selected = capability;
      selected["reserved_memory_bytes"] = required_memory;
      break;
    }
  }
  if (selected.is_null())
    Fail("no_capacity", "No compatible task runtime is available.");
  Statement save(db_.get(),
                 "INSERT INTO tasks(peer,id,digest,request,capability,phase,"
                 "deadline,reservation_deadline,updated,requester_user_id) "
                 "VALUES(?1,?2,?3,?4,?5,'reserved',?6,?7,?8,?9)");
  save.BindText(1, peer);
  save.BindText(2, id);
  save.BindText(3, Digest(task));
  save.BindText(4, task.dump());
  save.BindText(5, selected.dump());
  save.BindInt64(6, task.at("deadline_ms"));
  save.BindInt64(7, std::min(task.at("deadline_ms").get<std::int64_t>(),
                             clock_() + 30000));
  save.BindInt64(8, clock_());
  save.BindInt(9, requester_user_id);
  save.StepDone();
  transaction.Commit();
  return State(peer, id, 0);
}

TaskDelegation::Json TaskDelegation::State(const std::string &peer,
                                           const std::string &id,
                                           std::int64_t after) {
  std::lock_guard lock(mutex_);
  Text(id);
  if (after < 0)
    Fail("invalid_cursor", "Use a nonnegative event sequence.");
  Statement expire(
      db_.get(),
      "UPDATE tasks SET phase=CASE WHEN cancelled=1 THEN 'cancelled' "
      "ELSE 'failed' END,request=json_object('operation',"
      "json_extract(request,'$.operation')) WHERE peer=?1 AND id=?2 "
      "AND phase='reserved' AND (reservation_deadline<=?3 OR deadline<=?3 OR "
      "cancelled=1)");
  expire.BindText(1, peer);
  expire.BindText(2, id);
  expire.BindInt64(3, clock_());
  expire.StepDone();
  Statement query(db_.get(), "SELECT phase,result,sequence FROM tasks WHERE "
                             "peer=?1 AND id=?2");
  query.BindText(1, peer);
  query.BindText(2, id);
  if (!query.StepRow())
    Fail("task_not_found", "The task does not belong to this caller.");
  const auto last = sqlite3_column_int64(query.raw(), 2);
  if (after > last)
    Fail("invalid_cursor", "The event sequence exceeds the task progress.");
  Json result = {{"id", id},
                 {"phase", ToColumnText(query.raw(), 0)},
                 {"result", Json::parse(ToColumnText(query.raw(), 1))},
                 {"sequence", last},
                 {"events", Json::array()}};
  Statement events(db_.get(),
                   "SELECT sequence,payload FROM events WHERE peer=?1 AND "
                   "id=?2 AND sequence>?3 ORDER BY sequence LIMIT 16");
  events.BindText(1, peer);
  events.BindText(2, id);
  events.BindInt64(3, after);
  while (events.StepRow())
    result["events"].push_back(
        {{"sequence", sqlite3_column_int64(events.raw(), 0)},
         {"payload", Json::parse(ToColumnText(events.raw(), 1))}});
  result["next_sequence"] = result.at("events").empty()
                                ? Json(after)
                                : result.at("events").back().at("sequence");
  result["has_more_events"] = result.at("next_sequence") < last;
  return result;
}

bool TaskDelegation::IsCancelled(const std::string &peer,
                                 const std::string &id) {
  std::lock_guard lock(mutex_);
  Statement query(db_.get(), "SELECT cancelled,deadline FROM tasks WHERE "
                             "peer=?1 AND id=?2");
  query.BindText(1, peer);
  query.BindText(2, id);
  return stopping_ || !query.StepRow() || sqlite3_column_int(query.raw(), 0) ||
         sqlite3_column_int64(query.raw(), 1) <= clock_();
}

bool TaskDelegation::AddEvent(const std::string &peer, const std::string &id,
                              const Json &event) {
  if (event.dump().size() > 65536 || IsCancelled(peer, id))
    return false;
  std::lock_guard lock(mutex_);
  Statement count(db_.get(),
                  "SELECT COUNT(*) FROM events WHERE peer=?1 AND id=?2");
  count.BindText(1, peer);
  count.BindText(2, id);
  count.StepRow();
  // Stop rather than silently drop frames or grow an unbounded stream buffer.
  if (sqlite3_column_int(count.raw(), 0) >= 256)
    return false;
  Transaction transaction(db_.get());
  Statement next(db_.get(),
                 "UPDATE tasks SET sequence=sequence+1 WHERE peer=?1 "
                 "AND id=?2 RETURNING sequence");
  next.BindText(1, peer);
  next.BindText(2, id);
  next.StepRow();
  const auto sequence = sqlite3_column_int64(next.raw(), 0);
  next.StepDone();
  Statement save(db_.get(), "INSERT INTO events VALUES(?1,?2,?3,?4)");
  save.BindText(1, peer);
  save.BindText(2, id);
  save.BindInt64(3, sequence);
  save.BindText(4, event.dump());
  save.StepDone();
  transaction.Commit();
  return true;
}

void TaskDelegation::Finish(const std::string &peer, const std::string &id,
                            const std::string &phase, const Json &result) {
  std::lock_guard lock(mutex_);
  Statement save(
      db_.get(),
      "UPDATE tasks SET phase=?3,result=?4,updated=?5,request=CASE WHEN ?3 IN "
      "('completed','failed','cancelled') THEN json_object('operation',"
      "json_extract(request,'$.operation')) ELSE request END "
      "WHERE peer=?1 AND id=?2");
  save.BindText(1, peer);
  save.BindText(2, id);
  save.BindText(3, phase);
  save.BindText(4, result.dump());
  save.BindInt64(5, clock_());
  save.StepDone();
}

TaskDelegation::Json TaskDelegation::Start(const std::string &peer,
                                           const std::string &id) {
  std::lock_guard lock(mutex_);
  Statement query(db_.get(),
                  "SELECT request,capability,phase,reservation_deadline,requester_user_id "
                  "FROM tasks WHERE peer=?1 AND id=?2");
  query.BindText(1, peer);
  query.BindText(2, id);
  if (!query.StepRow())
    Fail("task_not_found", "Reserve the task before execution.");
  const auto phase = ToColumnText(query.raw(), 2);
  if (phase != "reserved")
    return State(peer, id, 0);
  if (sqlite3_column_int64(query.raw(), 3) <= clock_() || IsCancelled(peer, id))
    Fail("reservation_expired", "The task reservation is no longer active.");
  const auto task = Json::parse(ToColumnText(query.raw(), 0));
  const auto capability = Json::parse(ToColumnText(query.raw(), 1));
  const int requester_user_id = sqlite3_column_int(query.raw(), 4);
  if (peer == "local" && !LocalUserPermits(requester_user_id, capability)) {
    Finish(peer, id, "failed",
           {{"error", {{"code", "executor_denied"},
                       {"message", "The local user no longer has executor permission."}}}});
    return State(peer, id, 0);
  }
  Finish(peer, id, "running", Json::object());
  // Completed thread handles are reclaimed without waiting on running work.
  // Concurrency is bounded by the reservations above.
  std::erase_if(workers_,
                [](const Worker &worker) { return worker.done->load(); });
  const auto done = std::make_shared<std::atomic<bool>>(false);
  workers_.push_back(Worker{
      done, std::jthread([this, peer, id, task, capability, requester_user_id, done] {
        struct Completion {
          std::shared_ptr<std::atomic<bool>> done;
          ~Completion() { done->store(true); }
        } completion{done};
        const Cancelled cancelled = [this, peer, id] {
          return IsCancelled(peer, id);
        };
        const Emit emit = [this, peer, id](const Json &event) {
          return AddEvent(peer, id, event);
        };
        try {
          if (!capability.at("ready").get<bool>()) {
            if (peer == "local" && !LocalUserPermits(requester_user_id, capability)) {
              Fail("executor_denied", "The local user no longer has executor permission.");
            }
            if (!adapter_.prepare ||
                !capability.value("prepare_allowed", false))
              Fail("preparation_denied",
                   "Runtime preparation is not permitted.");
            adapter_.prepare(task, capability, cancelled);
          }
          if (cancelled()) {
            Finish(peer, id, "cancelled", Json::object());
            return;
          }
          if (peer == "local" && !LocalUserPermits(requester_user_id, capability)) {
            Fail("executor_denied", "The local user no longer has executor permission.");
          }
          const auto result =
              adapter_.execute(task, capability, emit, cancelled);
          if (!result.is_object() || result.dump().size() > Maximum / 2)
            Fail("result_too_large", "The task result exceeds its contract.");
          Finish(peer, id, cancelled() ? "cancelled" : "completed", result);
        } catch (const TaskDelegationError &error) {
          Finish(
              peer, id,
              error.code() == "executor_state_unknown" ? "interrupted"
              : cancelled()                            ? "cancelled"
                                                       : "failed",
              {{"error", {{"code", error.code()}, {"message", error.what()}}}});
        } catch (const std::exception &) {
          // Backend exceptions can contain credentials, paths, or payloads.
          Finish(peer, id, cancelled() ? "cancelled" : "failed",
                 {{"error",
                   {{"code", "executor_failed"},
                    {"message", "The task executor failed."}}}});
        }
      })});
  return State(peer, id, 0);
}

TaskDelegation::Json TaskDelegation::Handle(const std::string &peer,
                                            const Json &policy,
                                            const Json &payload) {
  const auto action = payload.at("action").get<std::string>();
  if (action == "reserve")
    return Reserve(peer, policy, payload.at("task"));
  if (action == "capabilities") {
    Json capabilities = Json::array();
    const auto operation = payload.value("operation", std::string{});
    if (!operation.empty() && !Allowed(policy, "receive_operations", operation))
      Fail("operation_denied", "This peer cannot discover that operation.");
    for (const auto &capability : adapter_.capabilities(operation))
      if (Allowed(policy, "receive_operations", capability.at("operation")))
        capabilities.push_back(capability);
    Json response = {{"capabilities", capabilities},
                     {"observed_at_ms", clock_()}};
    // ADDITIVE per-node load report: the local controller's own
    // self-report. Absent or non-object when the adapter does not provide
    // one — the peer then behaves as an old peer, and the consumer keeps
    // its controller-level fallback.
    if (adapter_.node_load_report) {
      const auto report = adapter_.node_load_report();
      if (report.is_object() && !report.is_null())
        response["node_load_report"] = std::move(report);
    }
    return response;
  }
  const auto id = payload.at("id").get<std::string>();
  std::lock_guard lock(mutex_);
  Statement task(db_.get(),
                 "SELECT request FROM tasks WHERE peer=?1 AND id=?2");
  task.BindText(1, peer);
  task.BindText(2, id);
  if (!task.StepRow())
    Fail("task_not_found", "The task does not belong to this peer.");
  const auto operation =
      Json::parse(ToColumnText(task.raw(), 0)).at("operation");
  if (peer != "local" && !Allowed(policy, "receive_operations", operation))
    Fail("operation_denied", "This peer no longer has the task permission.");
  if (action == "execute")
    return Start(peer, id);
  if (action == "cancel") {
    Statement cancel(db_.get(),
                     "UPDATE tasks SET cancelled=1,phase=CASE WHEN "
                     "phase='reserved' THEN 'cancelled' ELSE phase END "
                     "WHERE peer=?1 AND id=?2");
    cancel.BindText(1, peer);
    cancel.BindText(2, id);
    cancel.StepDone();
    return State(peer, id, 0);
  }
  if (action == "read") {
    const auto after = payload.value("after", std::int64_t{0});
    const auto result = State(peer, id, after);
    Statement ack(
        db_.get(),
        "DELETE FROM events WHERE peer=?1 AND id=?2 AND sequence<=?3");
    ack.BindText(1, peer);
    ack.BindText(2, id);
    ack.BindInt64(3, after);
    ack.StepDone();
    return result;
  }
  Fail("operation_denied", "The task exchange action is not supported.");
}

void TaskDelegation::RecordPeerNodeLoadReport(const std::string &peer,
                                              const Json &raw) {
  // The only gate between a peer's untrusted load claims and any consumer:
  // parse (structural) -> validate (semantic) -> record the ACCEPTED
  // claims. Everything that is malformed is logged with a stable reason
  // code and dropped; a rejection never crashes and never affects the
  // task flow that called this.
  const auto report = naim::ParsePeerNodeLoadReport(raw);
  if (!report) {
    std::cerr << "delegation node_load_report dropped peer=" << peer
              << " reason=parse malformed or non-object report\n";
    return;
  }
  // Identity binding: the report must name the CALLING peer. An approved
  // controller cannot claim another controller's load.
  if (report->controller_name != peer) {
    std::cerr << "delegation node_load_report dropped peer=" << peer
              << " reason=identity report names '" << report->controller_name
              << "'\n";
    return;
  }
  const auto result = naim::ValidatePeerNodeLoadReport(
      *report, clock_(), naim::kPeerNodeLoadWindowMs);
  if (result.report_rejected) {
    std::cerr << "delegation node_load_report rejected peer=" << peer
              << " reason=" << result.report_rejection_reason << "\n";
    return;
  }
  for (const auto &rejection : result.rejected) {
    std::cerr << "delegation node_load_report rejected peer=" << peer
              << " node=" << (rejection.node_name.empty()
                                  ? std::string("<unnamed>")
                                  : rejection.node_name)
              << " reason=" << rejection.reason << "\n";
  }
  std::string expected_name = peer;
  if (planning_name_) {
    try {
      std::lock_guard lock(mutex_);
      const auto endpoint = Peer(peer).at("endpoint").get<std::string>();
      if (PlanningPeer(endpoint).at("identity").at("fingerprint") != peer)
        return;
      expected_name = planning_name_(endpoint);
    } catch (const std::exception &) {
      return;
    }
  }
  for (const auto &load : result.accepted) {
    if (load.node_name != expected_name)
      continue;
    naim::NodeLoadSnapshot snapshot;
    snapshot.node_name = load.node_name;
    snapshot.cpu = load.cpu;
    snapshot.gpu = load.gpu;
    snapshot.disk = load.disk;
    snapshot.min = load.min;
    snapshot.max = load.max;
    snapshot.observed_at_ms = load.observed_at_ms;
    // Keyed by the node name the L2 snapshot source looks peers up by.
    peer_loads_->Update(load.node_name, std::move(snapshot));
  }
}

TaskDelegation::Json TaskDelegation::LocalState(const std::string &owner,
                                                const std::string &id) {
  Statement query(db_.get(),
                  "SELECT peer,state FROM outbound WHERE owner=?1 AND id=?2");
  query.BindText(1, owner);
  query.BindText(2, id);
  if (!query.StepRow())
    Fail("task_not_found", "The task does not belong to this caller.");
  return {{"peer", ToColumnText(query.raw(), 0)},
          {"state", Json::parse(ToColumnText(query.raw(), 1))}};
}

TaskDelegation::Json TaskDelegation::Submit(const std::string &owner,
                                            int user_id, const Json &request) {
  if (user_id <= 0)
    Fail("executor_denied", "An authenticated local user is required.");
  if (stopping_)
    Fail("service_stopping", "Task execution is stopping.");
  Text(owner);
  const auto task = ValidateTask(request, clock_());
  const std::string id = task.at("id");
  Json remote_task = task;
  remote_task["id"] = "t-" + naim::ComputeSha256Hex(owner + "\n" + id);
  const Json initial = {{"id", remote_task.at("id")}, {"phase", "dispatching"}};
  {
    std::lock_guard lock(mutex_);
    Transaction transaction(db_.get());
    Statement existing(db_.get(),
                       "SELECT digest FROM outbound WHERE owner=?1 AND id=?2");
    existing.BindText(1, owner);
    existing.BindText(2, id);
    if (existing.StepRow()) {
      if (ToColumnText(existing.raw(), 0) != Digest(task))
        Fail("task_conflict", "The task ID already has different input.");
      transaction.Commit();
      return LocalState(owner, id).at("state");
    }
    Statement prune(
        db_.get(),
        "DELETE FROM outbound WHERE rowid IN (SELECT rowid FROM outbound "
        "WHERE owner=?1 AND json_extract(state,'$.phase') IN "
        "('completed','failed','cancelled') ORDER BY updated DESC "
        "LIMIT -1 OFFSET 256)");
    prune.BindText(1, owner);
    prune.StepDone();
    Statement count(db_.get(), "SELECT COUNT(*) FROM outbound");
    count.StepRow();
    if (sqlite3_column_int(count.raw(), 0) >= 8192)
      Fail("task_limit", "The task journal is full.");
    Statement claim(db_.get(),
                    "INSERT INTO outbound(owner,id,digest,peer,operation,"
                    "state,updated) VALUES(?1,?2,?3,'',?4,?5,?6)");
    claim.BindText(1, owner);
    claim.BindText(2, id);
    claim.BindText(3, Digest(task));
    claim.BindText(4, task.at("operation").get<std::string>());
    claim.BindText(5, initial.dump());
    claim.BindInt64(6, clock_());
    claim.StepDone();
    transaction.Commit();
  }
  auto cancelled = [&] {
    std::lock_guard lock(mutex_);
    Statement query(db_.get(),
                    "SELECT cancelled FROM outbound WHERE owner=?1 AND id=?2");
    query.BindText(1, owner);
    query.BindText(2, id);
    return !query.StepRow() || sqlite3_column_int(query.raw(), 0) != 0;
  };
  auto save = [&](const std::string &peer, Json state) {
    std::lock_guard lock(mutex_);
    Statement update(db_.get(),
                     "UPDATE outbound SET peer=?3,state=?4,updated=?5 WHERE "
                     "owner=?1 AND id=?2");
    update.BindText(1, owner);
    update.BindText(2, id);
    update.BindText(3, peer);
    Json receipt = state;
    receipt.erase("events");
    receipt.erase("result");
    update.BindText(4, receipt.dump());
    update.BindInt64(5, clock_());
    update.StepDone();
    return state;
  };
  const Json uncertain = {{"id", remote_task.at("id")}, {"phase", "uncertain"}};
  try {
    const auto reserved = Reserve("local", Json::object(), remote_task, user_id);
    save("local", reserved);
    if (cancelled())
      return Cancel(owner, id);
    return save("local", Start("local", remote_task.at("id")));
  } catch (const TaskDelegationError &error) {
    if (error.code() != "no_capacity") {
      save("local", {{"id", remote_task.at("id")},
                     {"phase", "failed"},
                     {"error", {{"code", error.code()}}}});
      throw;
    }
  }
  // A leader can rank existing approvals. It cannot change local trust or policy.
  Json preferred;
  std::function<Json(const Json &)> resolver;
  {
    std::lock_guard lock(mutex_);
    resolver = leader_pairing_resolver_;
  }
  if (resolver) {
    try {
      const auto proposal = resolver(remote_task);
      if (proposal.is_object() && proposal.contains("endpoint")) {
        const auto approved = PlanningPeer(proposal.at("endpoint"));
        if (approved.at("identity") == proposal.at("identity"))
          preferred = approved;
      }
    } catch (const std::exception &) {
      // Continue with the administrator's approved peers.
    }
  }
  auto peers = Peers();
  if (!preferred.is_null()) {
    std::stable_partition(peers.begin(), peers.end(), [&](const Json &entry) {
      return entry.at("approval") == preferred;
    });
  }
  const auto discovery_deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(5);
  for (const auto &entry : peers) {
    if (std::chrono::steady_clock::now() >= discovery_deadline)
      break;
    if (cancelled())
      return save("", {{"id", remote_task.at("id")}, {"phase", "cancelled"}});
    const auto approval = entry.at("approval");
    if (!entry.at("active").get<bool>() ||
        !Allowed(approval.at("policy"), "send_operations",
                 task.at("operation")) ||
        task.at("deadline_ms").get<std::int64_t>() - clock_() >
            approval.at("policy").at("max_duration_ms").get<std::int64_t>())
      continue;
    const std::string fingerprint = approval.at("identity").at("fingerprint");
    Json capabilities;
    try {
      capabilities = Call(fingerprint, {{"action", "capabilities"},
                                        {"operation", task.at("operation")}});
    } catch (const std::exception &) {
      // Discovery cannot have started a task, so another approved peer is safe.
      continue;
    }
    bool fits = false;
    try {
      if (capabilities.contains("error") ||
          !capabilities.at("observed_at_ms").is_number_integer() ||
          capabilities.at("observed_at_ms") < clock_() - Window ||
          capabilities.at("observed_at_ms") > clock_() + Window ||
          !capabilities.at("capabilities").is_array() ||
          capabilities.at("capabilities").size() > 32)
        continue;
      for (const auto &capability : capabilities.at("capabilities"))
        fits = fits || Fits(remote_task, capability);
    } catch (const Json::exception &) {
      // A malformed discovery response cannot claim or execute this task.
      continue;
    }
    // ADDITIVE per-node load report: untrusted peer data. Its
    // acceptance never changes the legacy fit decision above; accepted
    // claims are recorded for the snapshot source, rejections are
    // logged and dropped (never crash, never select).
    if (peer_loads_ && capabilities.contains("node_load_report"))
      RecordPeerNodeLoadReport(
          fingerprint, capabilities.at("node_load_report"));
    if (!fits)
      continue;
    {
      std::lock_guard lock(mutex_);
      Transaction transaction(db_.get());
      Statement active(db_.get(), "SELECT COUNT(*) FROM outbound WHERE peer=?1 "
                                  "AND json_extract(state,'$.phase') NOT IN "
                                  "('completed','failed','cancelled')");
      active.BindText(1, fingerprint);
      active.StepRow();
      if (sqlite3_column_int(active.raw(), 0) >=
          approval.at("policy").at("max_concurrent").get<int>())
        continue;
      save(fingerprint, uncertain);
      transaction.Commit();
    }
    if (cancelled())
      return Cancel(owner, id);
    Json reserved;
    try {
      reserved =
          Call(fingerprint, {{"action", "reserve"}, {"task", remote_task}});
    } catch (const std::exception &) {
      // Poll this destination to recover a lost reservation receipt. Do not
      // choose another executor after any potentially mutating request.
      return save(fingerprint, uncertain);
    }
    if (reserved.contains("error")) {
      if (reserved.at("error").at("code") == "no_capacity")
        continue;
      reserved["id"] = remote_task.at("id");
      reserved["phase"] = "failed";
      return save(fingerprint, reserved);
    }
    if (cancelled())
      return Cancel(owner, id);
    try {
      return save(fingerprint,
                  Call(fingerprint,
                       {{"action", "execute"}, {"id", remote_task.at("id")}}));
    } catch (const std::exception &) {
      return save(fingerprint, uncertain);
    }
  }
  {
    std::lock_guard lock(mutex_);
    Statement erase(db_.get(), "DELETE FROM outbound WHERE owner=?1 AND id=?2");
    erase.BindText(1, owner);
    erase.BindText(2, id);
    erase.StepDone();
  }
  Fail("no_capacity", "No approved compatible task executor is available.");
}

TaskDelegation::Json TaskDelegation::Read(const std::string &owner,
                                          const std::string &id,
                                          std::int64_t after) {
  Json local;
  {
    std::lock_guard lock(mutex_);
    local = LocalState(owner, id);
  }
  if (local.at("peer") == "")
    return local.at("state");
  // Cancellation can race a lost reservation receipt. Repeat the cancellation
  // at its original destination before any recovery can start reserved work.
  bool cancelled = false;
  {
    std::lock_guard lock(mutex_);
    Statement query(db_.get(),
                    "SELECT cancelled FROM outbound WHERE owner=?1 AND id=?2");
    query.BindText(1, owner);
    query.BindText(2, id);
    cancelled = query.StepRow() && sqlite3_column_int(query.raw(), 0) != 0;
  }
  if (cancelled)
    (void)Cancel(owner, id);
  const std::string remote_id =
      "t-" + naim::ComputeSha256Hex(owner + "\n" + id);
  auto state =
      local.at("peer") == "local"
          ? Handle("local", Json::object(),
                   {{"action", "read"}, {"id", remote_id}, {"after", after}})
          : Call(local.at("peer"),
                 {{"action", "read"}, {"id", remote_id}, {"after", after}});
  if (state.contains("error")) {
    Fail(state.at("error").value("code", std::string("peer_refused")),
         "The peer refused the task state request.");
  } else if (state.at("id") != remote_id) {
    Fail("task_mismatch", "The peer returned a different task.");
  } else if (state.at("phase") == "reserved" && !cancelled) {
    // Idempotent execute recovers a reservation whose reply was lost.
    state = local.at("peer") == "local"
                ? Start("local", remote_id)
                : Call(local.at("peer"),
                       {{"action", "execute"}, {"id", remote_id}});
  }
  if (state.contains("error")) {
    Fail(state.at("error").value("code", std::string("peer_refused")),
         "The peer refused task receipt recovery.");
  }
  {
    std::lock_guard lock(mutex_);
    Statement save(
        db_.get(),
        "UPDATE outbound SET state=?3,updated=?4 WHERE owner=?1 AND id=?2");
    save.BindText(1, owner);
    save.BindText(2, id);
    Json receipt = state;
    receipt.erase("events");
    receipt.erase("result");
    save.BindText(3, receipt.dump());
    save.BindInt64(4, clock_());
    save.StepDone();
  }
  return state;
}

TaskDelegation::Json TaskDelegation::List(const std::string &owner) {
  std::lock_guard lock(mutex_);
  Text(owner);
  Statement query(
      db_.get(),
      "SELECT id,peer,operation,"
      "COALESCE(json_extract(state,'$.phase'),'dispatching'),updated,cancelled"
      " FROM outbound WHERE owner=?1 ORDER BY updated DESC LIMIT 512");
  query.BindText(1, owner);
  Json result = Json::array();
  while (query.StepRow()) {
    result.push_back({
        {"id", ToColumnText(query.raw(), 0)},
        {"peer", ToColumnText(query.raw(), 1)},
        {"operation", ToColumnText(query.raw(), 2)},
        {"phase", ToColumnText(query.raw(), 3)},
        {"updated", sqlite3_column_int64(query.raw(), 4)},
        {"cancelled", sqlite3_column_int(query.raw(), 5) == 1},
    });
  }
  return result;
}

TaskDelegation::Json TaskDelegation::Cancel(const std::string &owner,
                                            const std::string &id) {
  Json local;
  {
    std::lock_guard lock(mutex_);
    local = LocalState(owner, id);
    Statement cancel(
        db_.get(), "UPDATE outbound SET cancelled=1 WHERE owner=?1 AND id=?2");
    cancel.BindText(1, owner);
    cancel.BindText(2, id);
    cancel.StepDone();
  }
  if (local.at("peer") == "")
    return {{"id", id}, {"phase", "cancelled"}};
  const std::string remote_id =
      "t-" + naim::ComputeSha256Hex(owner + "\n" + id);
  if (local.at("peer") == "local") {
    std::lock_guard lock(mutex_);
    Statement cancel(db_.get(),
                     "UPDATE tasks SET cancelled=1,phase=CASE WHEN phase="
                     "'reserved' THEN 'cancelled' ELSE phase END WHERE "
                     "peer='local' AND id=?1");
    cancel.BindText(1, remote_id);
    cancel.StepDone();
    return State("local", remote_id, 0);
  }
  return Call(local.at("peer"), {{"action", "cancel"}, {"id", remote_id}});
}

TaskDelegation::Json TaskDelegation::Interrupted() {
  std::lock_guard lock(mutex_);
  Statement query(db_.get(),
                  "SELECT peer,id,request,deadline FROM tasks "
                  "WHERE phase='interrupted' ORDER BY updated LIMIT 32");
  Json result = Json::array();
  while (query.StepRow())
    result.push_back(
        {{"peer", ToColumnText(query.raw(), 0)},
         {"execution_id", ToColumnText(query.raw(), 1)},
         {"operation",
          Json::parse(ToColumnText(query.raw(), 2)).at("operation")},
         {"deadline_ms", sqlite3_column_int64(query.raw(), 3)}});
  return result;
}

TaskDelegation::Json TaskDelegation::ConfirmStopped(const std::string &peer,
                                                    const std::string &id,
                                                    const std::string &actor) {
  std::lock_guard lock(mutex_);
  Text(actor);
  const auto state = State(peer, id, 0);
  if (state.at("phase") != "interrupted")
    Fail("reconciliation_denied", "Only interrupted work can be reconciled.");
  Transaction transaction(db_.get());
  Finish(peer, id, "failed",
         {{"error",
           {{"code", "interrupted_execution_stopped"},
            {"message", "The local operator confirmed the backend stop."}}}});
  Statement audit(db_.get(),
                  "INSERT INTO reconciliation_audit VALUES(?1,?2,?3,?4)");
  audit.BindText(1, peer);
  audit.BindText(2, id);
  audit.BindText(3, actor);
  audit.BindInt64(4, clock_());
  audit.StepDone();
  Exec(db_.get(), "DELETE FROM reconciliation_audit WHERE rowid IN "
                  "(SELECT rowid FROM reconciliation_audit ORDER BY at_ms DESC "
                  "LIMIT -1 OFFSET 1024)");
  transaction.Commit();
  return State(peer, id, 0);
}

} // namespace naim::controller

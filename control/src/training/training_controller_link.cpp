#include "naim/control/training/training_controller_link.h"
#include "naim/http/peer_controller_client.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include "naim/text/json_depth.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <regex>
#include <set>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;
using naim::sqlite_store_support::Exec;
using naim::sqlite_store_support::ToColumnText;
constexpr auto Protocol = "naim-training-controller-link-v1";
constexpr std::int64_t Window = 60000;

std::int64_t Now() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}
bool Digest(const std::string &text) {
  return std::regex_match(text, std::regex("[a-f0-9]{64}"));
}
void Text(const std::string &value, std::size_t maximum = 200) {
  if (value.empty() || value.size() > maximum ||
      std::any_of(value.begin(), value.end(),
                  [](unsigned char c) { return c < 32 || c == 127; }))
    throw std::invalid_argument(
        "Use a short nonempty name without control characters.");
}
class Transaction {
public:
  explicit Transaction(sqlite3 *database) : database_(database) {
    Exec(database_, "BEGIN IMMEDIATE");
  }
  ~Transaction() {
    if (!committed_)
      sqlite3_exec(database_, "ROLLBACK", nullptr, nullptr, nullptr);
  }
  void Commit() {
    Exec(database_, "COMMIT");
    committed_ = true;
  }

private:
  sqlite3 *database_;
  bool committed_ = false;
};

Json CheckedApproval(const Json &value) {
  const auto identity = value.at("identity");
  const auto key = identity.at("public_key_base64").get<std::string>();
  const auto fingerprint = identity.at("fingerprint").get<std::string>();
  if (identity.at("protocol") != Protocol ||
      naim::DecodeBytesBase64(key).size() != 32 || !Digest(fingerprint) ||
      naim::ComputeKeyFingerprintHex(key) != fingerprint)
    throw std::invalid_argument(
        "The controller identity or fingerprint is invalid.");
  const auto name = value.at("name").get<std::string>();
  const auto endpoint = PeerControllerClient::Endpoint(value.at("endpoint"));
  Text(name, 120);
  const auto policy = value.at("policy");
  if (!policy.at("send_checks").is_boolean() ||
      !policy.at("receive_checks").is_boolean() ||
      (!policy.at("send_checks").get<bool>() &&
       !policy.at("receive_checks").get<bool>()) ||
      !policy.at("max_gpu_ms").is_number_integer() ||
      policy.at("max_gpu_ms") <= 0 || policy.at("max_gpu_ms") > 86400000 ||
      !policy.at("max_gpus").is_number_integer() ||
      policy.at("max_gpus") <= 0 || policy.at("max_gpus") > 64)
    throw std::invalid_argument(
        "Set a check direction and bounded GPU time and count.");
  const auto nodes = policy.at("nodes");
  if (!nodes.is_array() || nodes.empty() || nodes.size() > 64)
    throw std::invalid_argument("Approve at least one target node.");
  std::set<std::string> names;
  for (const auto &node : nodes) {
    const auto text = node.get<std::string>();
    if (!std::regex_match(text,
                          std::regex("[A-Za-z0-9][A-Za-z0-9._-]{0,127}")) ||
        !names.insert(text).second)
      throw std::invalid_argument("Use distinct target node names.");
  }
  const auto runtimes = policy.at("runtimes");
  if (!runtimes.is_array() || runtimes.empty() || runtimes.size() > 32)
    throw std::invalid_argument(
        "Approve the check runtimes and their image digests.");
  std::set<std::string> runtime_keys;
  Json checked_runtimes = Json::array();
  for (const auto &runtime : runtimes) {
    if (runtime.at("action") != "load" && runtime.at("action") != "evaluate")
      throw std::invalid_argument(
          "Controller links permit loading and evaluation only.");
    if (runtime.at("platform") != "linux/amd64" &&
        runtime.at("platform") != "linux/arm64")
      throw std::invalid_argument("Choose a supported CUDA runtime platform.");
    for (const auto *field : {"executor", "operation"})
      if (!std::regex_match(runtime.at(field).get<std::string>(),
                            std::regex("[A-Za-z0-9][A-Za-z0-9._-]{0,127}")))
        throw std::invalid_argument(
            "Use a registered check executor and operation.");
    if (!std::regex_match(
            runtime.at("image").get<std::string>(),
            std::regex("[A-Za-z0-9][A-Za-z0-9._:/-]*@sha256:[a-f0-9]{64}")))
      throw std::invalid_argument(
          "Use distinct check runtimes with immutable image digests.");
    Json checked = {{"action", runtime.at("action")},
                    {"platform", runtime.at("platform")},
                    {"executor", runtime.at("executor")},
                    {"operation", runtime.at("operation")},
                    {"image", runtime.at("image")}};
    if (!runtime_keys.insert(checked.dump()).second)
      throw std::invalid_argument("Approve each check runtime once.");
    checked_runtimes.push_back(std::move(checked));
  }
  Json file_sources = Json::array();
  std::set<std::string> source_nodes;
  if (policy.contains("file_sources")) {
    const auto &sources = policy.at("file_sources");
    if (!sources.is_array() || sources.size() > 32 ||
        (!sources.empty() && !policy.at("send_checks").get<bool>()))
      throw std::invalid_argument(
          "Approve bounded local file sources on a sending controller link.");
    for (const auto &source : sources) {
      const auto node = source.at("node_name").get<std::string>();
      if (!std::regex_match(node,
                            std::regex("[A-Za-z0-9][A-Za-z0-9._-]{0,127}")) ||
          !source_nodes.insert(node).second)
        throw std::invalid_argument(
            "Use distinct registered local storage node names.");
      file_sources.push_back(
          {{"node_name", node},
           {"endpoint", PeerControllerClient::Endpoint(source.at("endpoint"))}});
    }
  }
  // Keep only the approved fields; private keys or arbitrary manifest fields
  // cannot enter public peer responses through an imported JSON document.
  Json approval = {{"identity",
                    {{"protocol", Protocol},
                     {"public_key_base64", key},
                     {"fingerprint", fingerprint}}},
                   {"name", name},
                   {"endpoint", endpoint},
                   {"policy",
                    {{"send_checks", policy.at("send_checks")},
                     {"receive_checks", policy.at("receive_checks")},
                     {"max_gpu_ms", policy.at("max_gpu_ms")},
                     {"max_gpus", policy.at("max_gpus")},
                     {"nodes", nodes},
                     {"runtimes", checked_runtimes}}}};
  if (policy.contains("file_sources"))
    approval["policy"]["file_sources"] = file_sources;
  return approval;
}

void Audit(sqlite3 *database, const std::string &peer, const std::string &actor,
           const std::string &action, const Json &before, const Json &after,
           std::int64_t now) {
  Text(actor);
  Statement query(database,
                  "INSERT INTO "
                  "training_controller_link_audit(peer,actor,action,before_"
                  "json,after_json,at_ms) VALUES(?1,?2,?3,?4,?5,?6)");
  query.BindText(1, peer);
  query.BindText(2, actor);
  query.BindText(3, action);
  query.BindText(4, before.dump());
  query.BindText(5, after.dump());
  query.BindInt64(6, now);
  query.StepDone();
}
} // namespace

TrainingControllerLink::TrainingControllerLink(const std::string &database,
                                               Clock clock)
    : clock_(clock ? std::move(clock) : Clock(Now)) {
  const std::filesystem::path requested(database);
  if (std::filesystem::is_symlink(requested))
    throw std::runtime_error("Use a regular private controller database.");
  // Standard paths such as macOS /tmp can resolve through a directory link.
  // Resolve the parent before SQLite rejects links in the database path.
  const auto parent = requested.parent_path().empty()
                          ? std::filesystem::current_path()
                          : std::filesystem::canonical(requested.parent_path());
  const auto path = (parent / requested.filename()).string();
  sqlite3 *raw = nullptr;
  if (sqlite3_open_v2(path.c_str(), &raw,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
                          SQLITE_OPEN_FULLMUTEX | SQLITE_OPEN_NOFOLLOW,
                      nullptr) != SQLITE_OK) {
    if (raw)
      sqlite3_close(raw);
    throw std::runtime_error("Controller link storage is unavailable.");
  }
  db_.reset(raw);
  // The link signing key is stored with the controller's other private state.
  // Set private database permissions before any key can be written.
  for (const auto *suffix : {"", "-wal", "-shm", "-journal"}) {
    const std::filesystem::path file(path + suffix);
    if (!std::filesystem::exists(file))
      continue;
    if (std::filesystem::is_symlink(file))
      throw std::runtime_error(
          "Use regular private controller database files.");
    std::filesystem::permissions(file, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_write);
  }
  sqlite3_busy_timeout(raw, 5000);
  Exec(raw, "CREATE TABLE IF NOT EXISTS training_controller_link_identity(id "
            "INTEGER PRIMARY KEY CHECK(id=1),private_key TEXT NOT NULL);"
            "CREATE TABLE IF NOT EXISTS training_controller_links(fingerprint "
            "TEXT PRIMARY KEY,approval_json TEXT NOT NULL,active INTEGER NOT "
            "NULL CHECK(active IN (0,1)),updated_at_ms INTEGER NOT NULL);"
            "CREATE TABLE IF NOT EXISTS training_controller_link_nonces(peer "
            "TEXT NOT NULL,nonce TEXT NOT NULL,expires_at_ms INTEGER NOT "
            "NULL,PRIMARY KEY(peer,nonce));"
            "CREATE INDEX IF NOT EXISTS training_controller_link_nonce_expiry "
            "ON training_controller_link_nonces(expires_at_ms);"
            "CREATE TABLE IF NOT EXISTS training_controller_link_audit(id "
            "INTEGER PRIMARY KEY AUTOINCREMENT,peer TEXT NOT NULL,actor TEXT "
            "NOT NULL,action TEXT NOT NULL,before_json TEXT NOT "
            "NULL,after_json TEXT NOT NULL,at_ms INTEGER NOT NULL);");
}

std::string TrainingControllerLink::PrivateKey() {
  Statement read(
      db_.get(),
      "SELECT private_key FROM training_controller_link_identity WHERE id=1");
  if (read.StepRow())
    return ToColumnText(read.raw(), 0);
  const auto keys = naim::GenerateSigningKeypair();
  Statement save(
      db_.get(),
      "INSERT OR IGNORE INTO training_controller_link_identity VALUES(1,?1)");
  save.BindText(1, keys.private_key_base64);
  save.StepDone();
  Statement selected(
      db_.get(),
      "SELECT private_key FROM training_controller_link_identity WHERE id=1");
  if (!selected.StepRow())
    throw std::runtime_error("Cannot save the controller link identity.");
  return ToColumnText(selected.raw(), 0);
}

Json TrainingControllerLink::PublicIdentity() {
  const auto key = naim::DerivePublicKeyBase64(PrivateKey());
  return {{"protocol", Protocol},
          {"public_key_base64", key},
          {"fingerprint", naim::ComputeKeyFingerprintHex(key)}};
}

Json TrainingControllerLink::Approve(const Json &input,
                                     const std::string &actor) {
  const auto approval = CheckedApproval(input);
  const auto fingerprint =
      approval.at("identity").at("fingerprint").get<std::string>();
  if (fingerprint == PublicIdentity().at("fingerprint").get<std::string>())
    throw std::invalid_argument(
        "Select another controller, not this controller's own identity.");
  Transaction transaction(db_.get());
  Json before = nullptr;
  Statement previous(db_.get(),
                     "SELECT approval_json,active FROM "
                     "training_controller_links WHERE fingerprint=?1");
  previous.BindText(1, fingerprint);
  if (previous.StepRow())
    before = {{"approval", Json::parse(ToColumnText(previous.raw(), 0))},
              {"active", sqlite3_column_int(previous.raw(), 1) != 0}};
  Statement save(db_.get(),
                 "INSERT INTO training_controller_links VALUES(?1,?2,1,?3) ON "
                 "CONFLICT(fingerprint) DO UPDATE SET "
                 "approval_json=excluded.approval_json,active=1,updated_at_ms="
                 "excluded.updated_at_ms");
  save.BindText(1, fingerprint);
  save.BindText(2, approval.dump());
  save.BindInt64(3, clock_());
  save.StepDone();
  Audit(db_.get(), fingerprint, actor, "approve", before, approval, clock_());
  transaction.Commit();
  return approval;
}

void TrainingControllerLink::Revoke(const std::string &fingerprint,
                                    const std::string &actor) {
  Transaction transaction(db_.get());
  const auto before = Peer(fingerprint);
  Statement update(db_.get(), "UPDATE training_controller_links SET "
                              "active=0,updated_at_ms=?2 WHERE fingerprint=?1");
  update.BindText(1, fingerprint);
  update.BindInt64(2, clock_());
  update.StepDone();
  Audit(db_.get(), fingerprint, actor, "revoke", before, nullptr, clock_());
  transaction.Commit();
}

Json TrainingControllerLink::Peers() const {
  Json result = Json::array();
  Statement query(db_.get(), "SELECT approval_json,active,updated_at_ms FROM "
                             "training_controller_links ORDER BY fingerprint");
  while (query.StepRow()) {
    auto peer = Json::parse(ToColumnText(query.raw(), 0));
    peer["active"] = sqlite3_column_int(query.raw(), 1) != 0;
    peer["updated_at_ms"] = sqlite3_column_int64(query.raw(), 2);
    result.push_back(std::move(peer));
  }
  return result;
}

Json TrainingControllerLink::Peer(const std::string &fingerprint) const {
  if (!Digest(fingerprint))
    throw std::invalid_argument("Select an approved controller fingerprint.");
  Statement query(db_.get(),
                  "SELECT approval_json FROM training_controller_links WHERE "
                  "fingerprint=?1 AND active=1");
  query.BindText(1, fingerprint);
  if (!query.StepRow())
    throw std::invalid_argument(
        "This controller link has not been approved or has been revoked.");
  return Json::parse(ToColumnText(query.raw(), 0));
}

Json TrainingControllerLink::Exchange(const std::string &fingerprint,
                                      const Json &payload) {
  const auto request = Seal(fingerprint, payload);
  const auto response = PeerControllerClient::Send(
      Peer(fingerprint).at("endpoint"), PeerControllerClient::kTrainingPath, request);
  return Open(response, request.at("nonce"));
}

Json TrainingControllerLink::Seal(const std::string &fingerprint,
                                  const Json &payload,
                                  const std::string &request_nonce) {
  if (!payload.is_object() || payload.dump().size() > 4 * 1024 * 1024)
    throw std::invalid_argument("Use a bounded controller link message.");
  if (!request_nonce.empty() &&
      naim::DecodeBytesBase64(request_nonce).size() != 24)
    throw std::invalid_argument("Bind the response to a valid request nonce.");
  const auto peer = Peer(fingerprint);
  const auto identity = PublicIdentity();
  Json message = {{"protocol", Protocol},
                  {"issued_at_ms", clock_()},
                  {"payload", payload},
                  {"direction", request_nonce.empty() ? "request" : "response"},
                  {"request_nonce", request_nonce}};
  Json envelope = {
      {"protocol", Protocol},
      {"from", identity.at("fingerprint")},
      {"to", fingerprint},
      {"nonce", naim::RandomTokenBase64(24)},
      {"ciphertext",
       naim::SealForSigningPublicKeyBase64(
           message.dump(), peer.at("identity").at("public_key_base64"))}};
  envelope["signature"] =
      naim::SignDetachedBase64(envelope.dump(), PrivateKey());
  return envelope;
}

Json TrainingControllerLink::Open(const Json &envelope,
                                  const std::string &expected_request_nonce) {
  if (!envelope.is_object() || envelope.size() != 6 ||
      envelope.dump().size() > 6 * 1024 * 1024 ||
      envelope.at("protocol") != Protocol ||
      envelope.at("to") != PublicIdentity().at("fingerprint"))
    throw std::invalid_argument(
        "The controller link message has the wrong destination or protocol.");
  const auto peer = Peer(envelope.at("from"));
  const auto nonce = envelope.at("nonce").get<std::string>();
  if (naim::DecodeBytesBase64(nonce).size() != 24)
    throw std::invalid_argument(
        "The controller link message needs a valid nonce.");
  auto signed_message = envelope;
  signed_message.erase("signature");
  if (!naim::VerifyDetachedBase64(signed_message.dump(),
                                  envelope.at("signature"),
                                  peer.at("identity").at("public_key_base64")))
    throw std::invalid_argument("The controller link signature is invalid.");
  const std::string text = naim::OpenSealedWithSigningPrivateKeyBase64(
      envelope.at("ciphertext"), PrivateKey());
  if (naim::JsonDepth::IsTooDeep(text))
    throw std::invalid_argument(
        "The controller link message has too many levels.");
  const auto message = Json::parse(text);
  const auto now = clock_();
  if (message.at("protocol") != Protocol ||
      !message.at("issued_at_ms").is_number_integer() ||
      message.at("issued_at_ms") < now - Window ||
      message.at("issued_at_ms") > now + Window ||
      message.at("direction") !=
          (expected_request_nonce.empty() ? "request" : "response") ||
      message.at("request_nonce") != expected_request_nonce ||
      !message.at("payload").is_object())
    throw std::invalid_argument("The controller link message is expired or "
                                "belongs to another request.");
  Transaction transaction(db_.get());
  Statement cleanup(
      db_.get(),
      "DELETE FROM training_controller_link_nonces WHERE expires_at_ms<?1");
  cleanup.BindInt64(1, now);
  cleanup.StepDone();
  Statement count(
      db_.get(),
      "SELECT COUNT(*) FROM training_controller_link_nonces WHERE peer=?1");
  count.BindText(1, envelope.at("from"));
  count.StepRow();
  if (sqlite3_column_int(count.raw(), 0) >= 4096)
    throw std::invalid_argument(
        "This controller link has too many recent requests.");
  Statement consume(
      db_.get(),
      "INSERT OR IGNORE INTO training_controller_link_nonces VALUES(?1,?2,?3)");
  consume.BindText(1, envelope.at("from"));
  consume.BindText(2, nonce);
  consume.BindInt64(3, now + 2 * Window);
  consume.StepDone();
  if (sqlite3_changes(db_.get()) != 1)
    throw std::invalid_argument(
        "The controller link message was already used.");
  transaction.Commit();
  return {{"peer", peer}, {"payload", message.at("payload")}, {"nonce", nonce}};
}
} // namespace naim::controller

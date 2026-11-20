#include "mcp/mcp_keys.h"
#include "naim/security/crypto_utils.h"
#include "model/model_library_metadata.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include "training/training_budget.h"
#include <atomic>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>
#include <vector>

namespace {
using Json = nlohmann::json;
void Check(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
template <class F> void Reject(F operation, const char *message) {
  bool failed = false;
  try {
    operation();
  } catch (const std::exception &) {
    failed = true;
  }
  Check(failed, message);
}
} // namespace
int mcp_keys_tests() {
  using namespace naim::controller;
  const auto directory =
      std::filesystem::temp_directory_path() /
      ("naim-mcp-check-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(directory);
  struct Cleanup {
    std::filesystem::path path;
    ~Cleanup() { std::filesystem::remove_all(path); }
  } cleanup{directory};
  const auto path = (directory / "controller.sqlite").string();
  sqlite3 *raw = nullptr;
  Check(sqlite3_open(path.c_str(), &raw) == SQLITE_OK, "open fixture");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
    naim::sqlite_store_support::Exec(
        raw, "CREATE TABLE users(id INTEGER PRIMARY KEY,role TEXT NOT NULL,"
             "disabled INTEGER NOT NULL DEFAULT 0);"
             "INSERT INTO users(id,role) "
             "VALUES(1,'admin'),(2,'training_operator'),(3,'user');");
    McpKeys keys(path);
    Json policy{
        {"name", "Training check"},
        {"model", "External model A"},
        {"gpu_limit_hours", .01},
        {"permissions", {{"training", {{"read", true}, {"manage", true}}}}},
        {"model_delete", "training"}};
    auto first = keys.Issue(2, policy), second = keys.Issue(2, policy);
    const std::string id = first.at("key").at("id"),
                      other = second.at("key").at("id");
    const std::string secret = first.at("secret");
    Check(secret != second.at("secret").get<std::string>(),
          "two models share a credential");
    Check(keys.Authenticate(secret).at("owner_user_id") == 2,
          "owner identity changed");
    Check(secret.starts_with("naim_key_"), "new keys use the access key prefix");
    Check(first.at("key").at("scopes") ==
              Json::array({"controller:read", "training:write"}),
          "training permissions did not map to scopes");
    Check(keys.List(3).empty() && keys.List(2).size() == 2,
          "personal key list leaked");
    Check(keys.List(1, true).size() == 2, "administrator key list missing");
    Reject([&] { keys.Authenticate("Bearer " + secret); },
           "non-key input authenticated");
    naim::sqlite_store_support::Exec(raw, "UPDATE users SET disabled=1 WHERE id=2;");
    Reject([&] { keys.Authenticate(secret); },
           "a key of a disabled owner authenticated");
    naim::sqlite_store_support::Exec(raw, "UPDATE users SET disabled=0 WHERE id=2;");
    Reject([&] { keys.Issue(3, policy); },
           "ordinary user gained training management");
    auto forbidden = policy;
    forbidden["permissions"]["models"]["manage"] = true;
    Reject([&] { keys.Issue(2, forbidden); },
           "training operator gained model administrator rights");
    forbidden = policy;
    forbidden["permissions"]["unknown"] = {{"read", true}};
    Reject([&] { keys.Issue(1, forbidden); }, "unknown permission accepted");
    Check(!McpKeys::Allows(first.at("key"), "knowledge", false),
          "permission default is open");
    {
      naim::SqliteStatement q(
          raw, "SELECT token_hash,policy_json FROM service_accounts WHERE id=?1");
      q.BindText(1, id);
      Check(q.StepRow(), "key not persisted");
      Check(naim::sqlite_store_support::ToColumnText(q.raw(), 0) != secret &&
                naim::sqlite_store_support::ToColumnText(q.raw(), 1)
                        .find(secret) == std::string::npos,
            "plaintext key persisted");
    }
    naim::sqlite_store_support::Exec(raw, "PRAGMA journal_mode=WAL");
    std::atomic<int> authentication_failures{0};
    std::vector<std::thread> authentication_threads;
    for (int worker = 0; worker < 4; ++worker)
      authentication_threads.emplace_back([&] {
        try {
          McpKeys concurrent(path);
          for (int request = 0; request < 30; ++request)
            concurrent.Authenticate(secret);
        } catch (const std::exception &) {
          ++authentication_failures;
        }
      });
    for (auto &thread : authentication_threads)
      thread.join();
    Check(authentication_failures == 0,
          "concurrent valid keys failed authentication in WAL storage");
    const auto rotated = keys.Rotate(id);
    Reject([&] { keys.Authenticate(secret); }, "old secret survived rotation");
    Check(keys.Authenticate(rotated.at("secret")).at("id") == id,
          "rotation changed key identity");
    auto stale = keys.Read(id);
    auto updated = keys.Update(
        id, {{"revision", stale.at("revision")}, {"name", "Updated label"}});
    Reject(
        [&] {
          keys.Update(id, {{"revision", stale.at("revision")},
                           {"name", "Lost update"}});
        },
        "stale update accepted");
    keys.OwnDraft("draft-one", id, 2);
    Check(keys.OwnsDraft("draft-one", 2) && !keys.OwnsDraft("draft-one", 3),
          "draft owner leaked");
    Check(keys.ClaimRequest(id, "change-1", "fingerprint").at("state") ==
              "claimed",
          "request not claimed");
    Check(keys.ClaimRequest(id, "change-1", "fingerprint").at("state") ==
              "pending",
          "duplicate change executed");
    Reject([&] { keys.ClaimRequest(id, "change-1", "different"); },
           "request ID accepted different input");
    Check(keys.ClaimRequest(id, "failed-change", "fingerprint").at("state") ==
              "claimed",
          "second request not claimed");
    keys.ReleaseRequest(id, "failed-change");
    Check(keys.ClaimRequest(id, "failed-change", "fingerprint").at("state") ==
              "claimed",
          "a released request could not run again");
    keys.FinishRequest(id, "change-1",
                       {{"status_code", 202}, {"run_id", "run-one"}});
    keys.ReleaseRequest(id, "change-1");
    Check(keys.ClaimRequest(id, "change-1", "fingerprint")
                  .at("response")
                  .at("run_id") == "run-one",
          "duplicate receipt lost");
    TrainingBudgetLedger ledger(path);
    const auto budget = ledger.Create("MCP quota acceptance", 1, 2, 2)
                            .at("id")
                            .get<std::string>();
    for (const auto *run : {"run-one", "run-two"}) {
      naim::SqliteStatement q(raw,
                              "INSERT INTO mcp_run_origins VALUES(?1,?2,2)");
      q.BindText(1, run);
      q.BindText(2, id);
      q.StepDone();
    }
    std::atomic<int> successes{0};
    std::vector<std::thread> threads;
    for (int i = 0; i < 2; ++i)
      threads.emplace_back([&, i] {
        try {
          TrainingBudgetLedger parallel(path);
          parallel.Reserve(budget, "reserve-" + std::to_string(i),
                           i ? "run-two" : "run-one",
                           "job-" + std::to_string(i), "buildhost", 1, 30000);
          successes++;
        } catch (const std::exception &) {
        }
      });
    for (auto &thread : threads)
      thread.join();
    Check(successes == 1, "parallel runs exceeded the key allowance");
    Check(keys.Read(id).at("usage").at("reserved_gpu_ms") == 30000,
          "key quota did not include other runs");
    const auto lease = ledger.Leases(budget).at(0);
    const std::string lease_id = lease.at("id");
    Reject(
        [&] {
          keys.Update(id, {{"revision", updated.at("revision")},
                           {"gpu_limit_hours", 0}});
        },
        "limit dropped below reservations");
    updated = keys.Update(
        id, {{"revision", updated.at("revision")}, {"enabled", false}});
    Check(!keys.CanTrainRun("run-one"), "disabled key may train");
    Reject([&] { ledger.Activate(lease_id, 123, "buildhost"); },
           "disabled key activated queued GPU work");
    ledger.CancelQueued(lease_id);
    updated = keys.Update(
        id, {{"revision", updated.at("revision")}, {"enabled", true}});
    const auto active = ledger.Reserve(budget, "active", "run-one",
                                       "active-job", "buildhost", 1, 30000);
    ledger.Activate(active.at("id"), 124, "buildhost");
    ledger.Observe(active.at("id"), 124, 12000);
    ledger.Settle(active.at("id"), 124, 14000, "checked-final-receipt");
    ledger.Settle(active.at("id"), 124, 14000, "checked-final-receipt");
    Check(keys.Read(id).at("usage").at("used_gpu_ms") == 14000,
          "settlement charged GPU time twice");
    Check(McpKeys(path).Read(id).at("usage").at("used_gpu_ms") == 14000,
          "restart reset the key allowance");
    const auto independent = ledger.Reserve(budget, "ordinary", "ordinary-run",
                                            "ordinary-job", "buildhost", 1, 30000);
    ledger.CancelQueued(independent.at("id"));
    Check(keys.Read(other).at("usage").at("used_gpu_ms") == 0,
          "another model's quota was charged");
    updated = keys.Update(id, {{"revision", updated.at("revision")},
                               {"revoked", true},
                               {"enabled", false}});
    Reject([&] { keys.Authenticate(rotated.at("secret")); },
           "revoked secret authenticated");
    Reject(
        [&] {
          keys.Update(
              id, {{"revision", updated.at("revision")}, {"revoked", false}});
        },
        "revocation reversed");
    Check(!keys.AuditList(id).empty(), "key activity not recorded");
    // The owner loses the training role: changes that keep training manage
    // are refused, but the key can still be revoked.
    naim::sqlite_store_support::Exec(raw,
                                     "UPDATE users SET role='user' WHERE id=2");
    const auto demoted = keys.Read(other);
    Reject(
        [&] {
          keys.Update(other, {{"revision", demoted.at("revision")},
                              {"name", "Renamed after demotion"}});
        },
        "a key kept rights above the owner's role");
    Check(keys.Update(other, {{"revision", demoted.at("revision")},
                              {"revoked", true},
                              {"enabled", false}})
                  .at("revoked") == true,
          "a key could not be revoked after the owner lost the role");
    ModelLibraryMetadata metadata(path);
    Json models = Json::array({{{"path", "/storage/model"},
                                {"name", "Original"},
                                {"node_name", "store01"}}});
    metadata.Apply(models);
    const std::string model_id = models.at(0).at("id");
    metadata.Update(
        model_id, 0,
        {{"name", "Readable model"}, {"tags", Json::array({"checked"})}});
    metadata.Apply(models);
    Check(models.at(0).at("name") == "Readable model" &&
              models.at(0).at("metadata_revision") == 1,
          "metadata not applied");
    Reject([&] { metadata.Update(model_id, 0, {{"name", "Stale"}}); },
           "stale model update accepted");
    Reject([&] { metadata.Update(model_id, 1, {{"weights", "replacement"}}); },
           "metadata changed immutable weights");
    naim::sqlite_store_support::Exec(raw, "DELETE FROM service_accounts");
    Check(!keys.CanTrainRun("run-one"),
          "missing key kept its training permission");
    {
      // Keys from the former MCP key table keep their secret and rights.
      const auto legacy_path = (directory / "legacy.sqlite").string();
      sqlite3 *legacy_raw = nullptr;
      Check(sqlite3_open(legacy_path.c_str(), &legacy_raw) == SQLITE_OK,
            "open legacy fixture");
      std::unique_ptr<sqlite3, decltype(&sqlite3_close)> legacy_db(
          legacy_raw, sqlite3_close);
      const std::string legacy_secret = "naim_mcp_legacy-secret";
      const Json legacy_policy{
          {"name", "Legacy key"},
          {"model", "Model B"},
          {"enabled", true},
          {"revoked", false},
          {"expires_at_unix", 0},
          {"gpu_limit_hours", 2.5},
          {"model_delete", "none"},
          {"permissions",
           {{"planes", {{"read", true}, {"manage", true}}},
            {"knowledge", {{"read", true}, {"manage", false}}}}}};
      naim::sqlite_store_support::Exec(
          legacy_raw,
          "CREATE TABLE users(id INTEGER PRIMARY KEY,role TEXT NOT NULL,"
          "disabled INTEGER NOT NULL DEFAULT 0);"
          "INSERT INTO users(id,role) VALUES(1,'admin');"
          "CREATE TABLE mcp_api_keys(id TEXT PRIMARY KEY,owner_user_id INTEGER "
          "NOT NULL,secret_hash TEXT NOT NULL UNIQUE,prefix TEXT NOT NULL,"
          "policy_json TEXT NOT NULL,revision INTEGER NOT NULL DEFAULT 1,"
          "created_at_unix INTEGER NOT NULL,last_used_at_unix INTEGER NOT NULL "
          "DEFAULT 0);");
      {
        naim::SqliteStatement insert(
            legacy_raw, "INSERT INTO mcp_api_keys VALUES('legacy',1,?1,"
                        "'naim_mcp_lega',?2,3,1700000000,0)");
        insert.BindText(1, naim::ComputeSha256Hex(legacy_secret));
        insert.BindText(2, legacy_policy.dump());
        insert.StepDone();
      }
      McpKeys legacy_keys(legacy_path);
      const auto migrated = legacy_keys.Authenticate(legacy_secret);
      Check(migrated.at("id") == "legacy" && migrated.at("revision") == 3 &&
                migrated.at("name") == "Legacy key" &&
                migrated.at("gpu_limit_hours") == 2.5 &&
                migrated.at("expires_at_unix") == 0,
            "legacy key fields changed in migration");
      Check(McpKeys::Allows(migrated, "planes", true) &&
                McpKeys::Allows(migrated, "knowledge", false) &&
                !McpKeys::Allows(migrated, "knowledge", true) &&
                !McpKeys::Allows(migrated, "models", true),
            "legacy key rights changed in migration");
      naim::SqliteStatement table(
          legacy_raw,
          "SELECT 1 FROM sqlite_master WHERE name='mcp_api_keys'");
      Check(!table.StepRow(), "legacy MCP key table was not removed");
      const auto disabled = legacy_keys.Update(
          "legacy", {{"revision", 3}, {"enabled", false}});
      Check(!disabled.at("enabled").get<bool>(), "key was not disabled");
      Reject([&] { legacy_keys.Authenticate(legacy_secret); },
             "disabled key authenticated");
    }
    std::cout << "MCP key, role, rotation, idempotency, quota and model "
                 "metadata checks passed\n";
    return 0;
}

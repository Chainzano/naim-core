#include "naim/state/assignment_repository.h"
#include "naim/state/plane_runtime_token.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/control/infra/controller_event_service.h"
#include "naim/control/infra/controller_print_service.h"
#include "naim/control/scheduler/assignment_orchestration_service.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::HostAssignment MakeAssignment(
  const std::string& node_name,
  const std::string& plane_name,
  const std::string& assignment_type = "runtime-http-proxy") {
  naim::HostAssignment assignment;
  assignment.node_name = node_name;
  assignment.plane_name = plane_name;
  assignment.desired_generation = 0;
  assignment.max_attempts = 3;
  assignment.assignment_type = assignment_type;
  assignment.desired_state_json = "{}";
  assignment.status = naim::HostAssignmentStatus::Pending;
  assignment.status_message = "queued by test";
  return assignment;
}

std::filesystem::path TempDbPath(const std::string& name) {
  const auto suffix =
    std::chrono::steady_clock::now().time_since_epoch().count();
  return std::filesystem::temp_directory_path() /
         (name + "-" + std::to_string(suffix) + ".sqlite");
}

void ExecSql(const std::filesystem::path& db_path, const std::string& sql) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.string().c_str(), &db) != SQLITE_OK) {
    const std::string message = db == nullptr ? "unknown" : sqlite3_errmsg(db);
    if (db != nullptr) {
      sqlite3_close(db);
    }
    throw std::runtime_error("failed to open test sqlite db: " + message);
  }
  char* error_message = nullptr;
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error_message);
  if (rc != SQLITE_OK) {
    const std::string message =
      error_message == nullptr ? "unknown" : error_message;
    sqlite3_free(error_message);
    sqlite3_close(db);
    throw std::runtime_error("test sqlite exec failed: " + message);
  }
  sqlite3_close(db);
}

int TraceSqlStatement(
    unsigned trace_type,
    void* context,
    void* statement_pointer,
    void*) {
  if (trace_type != SQLITE_TRACE_STMT || context == nullptr ||
      statement_pointer == nullptr) {
    return 0;
  }
  const char* sql = sqlite3_sql(static_cast<sqlite3_stmt*>(statement_pointer));
  if (sql != nullptr) {
    static_cast<std::vector<std::string>*>(context)->emplace_back(sql);
  }
  return 0;
}

void HeldTrainingAssignmentsDoNotExecuteOrBlockOtherWork() {
  const auto db_path = TempDbPath("naim-held-training-check");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  auto held = MakeAssignment("target-node", "training:controller-check", "model-training-run");
  held.status = naim::HostAssignmentStatus::Held;
  held.id = store.EnsureHostAssignment(held);
  Expect(held.id > 0 && naim::ParseHostAssignmentStatus("held") == held.status,
         "a held check must have a real target-controller assignment identity");
  ExecSql(db_path, "UPDATE host_assignments SET updated_at=datetime('now','-1 day')");
  for (int pass = 0; pass < 3; ++pass)
    Expect(!store.ClaimNextHostAssignment("target-node"),
           "an unbound held check became executable or expired into the queue");
  Expect(store.LoadHostAssignment(held.id)->attempt_count == 0,
         "waiting for an external budget consumed an execution attempt");
  auto ordinary = MakeAssignment("target-node", "normal-work");
  ordinary.id = store.EnsureHostAssignment(ordinary);
  const auto first = store.ClaimNextHostAssignment("target-node");
  Expect(first && first->id == ordinary.id,
         "a held check blocked ordinary target-node control work");
  store.UpdateHostAssignmentStatus(held.id, naim::HostAssignmentStatus::Pending);
  const auto released = store.ClaimNextHostAssignment("target-node");
  Expect(released && released->id == held.id && released->attempt_count == 1,
         "a released check lost its original assignment identity or attempt");
  auto cancelled = held;
  cancelled.id = 0;
  cancelled.plane_name = "training:cancel-held";
  cancelled.id = store.EnsureHostAssignment(cancelled);
  store.SupersedeHostAssignmentsForPlane(cancelled.plane_name, "source cancelled");
  Expect(store.LoadHostAssignment(cancelled.id)->status == naim::HostAssignmentStatus::Superseded,
         "a prepared check could not be cancelled before dispatch");
  std::filesystem::remove(db_path);
}

void PlaneAssignmentHistoryUsesAnOrderedLookup() {
  const auto db_path = TempDbPath("naim-assignment-plane-lookup-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments({
      MakeAssignment("training-node", "training:reader", "model-training-run"),
      MakeAssignment("training-node", "other-plane"),
      MakeAssignment("other-node", "training:reader", "model-training-run"),
      MakeAssignment("training-node", "training:reader", "model-training-run")});
  const auto assignments = store.LoadHostAssignments(
      "training-node", std::nullopt, "training:reader");
  Expect(assignments.size() == 2 && assignments[0].id < assignments[1].id,
         "plane history must retain only matching attempts in ID order");

  sqlite3 *raw = nullptr;
  const int opened = sqlite3_open_v2(
      db_path.string().c_str(), &raw, SQLITE_OPEN_READONLY, nullptr);
  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw, sqlite3_close);
  Expect(opened == SQLITE_OK, "plane lookup test database must open");
  {
    naim::SqliteStatement statement(
        db.get(), "EXPLAIN QUERY PLAN SELECT id FROM host_assignments "
                  "WHERE node_name = ?1 AND plane_name = ?2 ORDER BY id ASC;");
    statement.BindText(1, "training-node");
    statement.BindText(2, "training:reader");
    bool bounded_lookup = false;
    while (statement.StepRow()) {
      const std::string detail = reinterpret_cast<const char *>(
          sqlite3_column_text(statement.raw(), 3));
      Expect(detail.find("TEMP B-TREE") == std::string::npos,
             "plane history must not sort unrelated assignment history");
      bounded_lookup = bounded_lookup ||
          (detail.find("plane_name=? AND node_name=?") != std::string::npos);
    }
    Expect(bounded_lookup,
           "plane history must search by both plane and node");
  }
  db.reset();
  std::filesystem::remove(db_path);
  std::cout << "ok: assignment-plane-ordered-lookup\n";
}

void LeaseRenewalPreservesProgressAndClaim() {
  const auto db_path = TempDbPath("naim-assignment-training-renewal-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments({MakeAssignment("training-node", "training:reader", "model-training-run")});
  const auto claimed = store.ClaimNextHostAssignment("training-node");
  Expect(claimed.has_value(), "training assignment should be claimed");
  const std::string progress = "{\"phase\":\"completed\",\"report\":{\"artifact_path\":\"/model\"}}";
  store.UpdateHostAssignmentProgress(claimed->id, progress);
  ExecSql(db_path, "UPDATE host_assignments SET updated_at=datetime('now','-65 seconds') WHERE id=" + std::to_string(claimed->id));
  Expect(!store.LoadActiveTransferAssignment("training-node", claimed->id),
         "an expired claim must not authorize uploads");
  Expect(store.RenewHostAssignmentLease(claimed->id), "claimed lease should be renewed");
  int cache_seconds = 0;
  Expect(store.LoadActiveTransferAssignment("training-node", claimed->id, &cache_seconds) &&
             cache_seconds == 2,
         "a fresh publication lease must allow bounded reuse");
  ExecSql(db_path, "UPDATE host_assignments SET updated_at=datetime('now','-58 seconds') WHERE id=" +
                       std::to_string(claimed->id));
  Expect(store.LoadActiveTransferAssignment("training-node", claimed->id, &cache_seconds) &&
             cache_seconds == 0,
         "a cache interval must not extend past lease expiry");
  Expect(store.RenewHostAssignmentLease(claimed->id), "renew before checking the queue");
  Expect(store.LoadHostAssignment(claimed->id)->progress_json == progress,
         "lease heartbeat must not overwrite a result or progress batch");
  Expect(!store.ClaimNextHostAssignment("training-node").has_value(),
         "renewed assignment must not be requeued");
  store.TransitionClaimedHostAssignment(claimed->id, naim::HostAssignmentStatus::Applied);
  Expect(!store.RenewHostAssignmentLease(claimed->id), "a heartbeat must not revive a terminal assignment");
  std::filesystem::remove(db_path);
  std::cout << "ok: assignment-lease-renewal-preserves-progress\n";
}

void ExplicitFinalizationReplacesPublicationRetry() {
  const auto path = TempDbPath("training-retry");
  naim::ControllerStore store(path.string());
  store.Initialize();
  auto work = MakeAssignment("worker", "training:job", "model-training-run");
  work.desired_state_json = R"({"job_id":"job"})";
  store.EnqueueHostAssignments({work});
  const auto first = store.ClaimNextHostAssignment("worker");
  Expect(first.has_value(), "initial training claim");
  const auto progress = nlohmann::json{{"report", {{"job_id", "job"},
      {"assignment_id", first->id}, {"storage_publication", {{"status", "failed"}}}}}}.dump();
  store.UpdateHostAssignmentProgress(first->id, progress);
  store.UpdateHostAssignmentStatus(first->id, naim::HostAssignmentStatus::Failed);
  Expect(store.RetryFailedHostAssignment(first->id), "retry publication");
  const auto publication = store.ClaimNextHostAssignment("worker");
  Expect(publication && publication->progress_json == progress, "retain publication receipt");
  store.UpdateHostAssignmentStatus(first->id, naim::HostAssignmentStatus::Failed);
  Expect(store.RetryFailedHostAssignment(first->id, "verify",
      R"({"job_id":"job","result_finalization_image":"approved"})"), "request CPU verification");
  const auto verify = store.ClaimNextHostAssignment("worker");
  Expect(verify && !nlohmann::json::parse(verify->progress_json).contains("report") &&
             nlohmann::json::parse(verify->desired_state_json).contains("result_finalization_image"),
         "CPU verification must not be skipped as a publication retry");
  std::filesystem::remove(path);
}

void EmptyAssignmentClaimDoesNotStartWriteTransaction() {
  const auto db_path = TempDbPath("naim-assignment-empty-claim-test");
  {
    naim::ControllerStore store(db_path.string());
    store.Initialize();
  }

  sqlite3* db = nullptr;
  Expect(
      sqlite3_open(db_path.string().c_str(), &db) == SQLITE_OK,
      "expected assignment test database to open");
  std::vector<std::string> statements;
  sqlite3_trace_v2(db, SQLITE_TRACE_STMT, TraceSqlStatement, &statements);
  const auto claimed =
      naim::AssignmentRepository(db).ClaimNextHostAssignment("idle-node");
  sqlite3_trace_v2(db, 0, nullptr, nullptr);
  sqlite3_close(db);

  Expect(!claimed.has_value(), "empty assignment queue should return no work");
  for (const auto& statement : statements) {
    Expect(
        statement.find("BEGIN IMMEDIATE") == std::string::npos,
        "empty assignment queue must not start a write transaction");
    Expect(
        statement.rfind("UPDATE host_assignments", 0) != 0,
        "empty assignment queue must not update assignment rows");
  }

  std::filesystem::remove(db_path);
  std::cout << "ok: empty-assignment-claim-read-only\n";
}

void RuntimeProxyInteractionClaimsAheadOfWebGatewayStatus() {
  const auto db_path = TempDbPath("naim-assignment-priority-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments(
    {MakeAssignment(
       "buildhost",
       "runtime-http-proxy:webgateway:maglev-service:webgateway-old"),
     MakeAssignment("buildhost", "runtime-http-proxy:maglev-service:chat-new")},
    "test supersede");

  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(claimed.has_value(), "expected a claimed assignment");
  Expect(
    claimed->plane_name == "runtime-http-proxy:maglev-service:chat-new",
    "interaction proxy should claim before webgateway status proxy");
  std::filesystem::remove(db_path);
  std::cout << "ok: runtime-proxy-interaction-priority\n";
}

void RuntimeProxyInteractionClaimsAheadOfFreshRollout() {
  const auto db_path = TempDbPath("naim-assignment-interaction-deadline-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments(
    {MakeAssignment("buildhost", "plane-rollout", "apply-node-state"),
     MakeAssignment("buildhost", "runtime-http-proxy:plane:chat")},
    "test deadline order");

  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(
    claimed.has_value() && claimed->assignment_type == "runtime-http-proxy",
    "interactive runtime request should claim ahead of a fresh rollout");
  std::filesystem::remove(db_path);
  std::cout << "ok: runtime-proxy-ahead-of-fresh-rollout\n";
}

void RuntimeProxySkillsClaimsAheadOfBulkKnowledge() {
  const auto db_path = TempDbPath("naim-assignment-skills-priority-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments(
    {MakeAssignment("buildhost", "runtime-http-proxy:knowledge-vault:plane:bulk"),
     MakeAssignment("buildhost", "runtime-http-proxy:skills:plane:resolve")},
    "test skills priority");
  ExecSql(
    db_path,
    "UPDATE host_assignments SET updated_at=datetime('now', '-10 seconds') "
    "WHERE plane_name LIKE 'runtime-http-proxy:knowledge-vault:%';");

  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(
    claimed.has_value() &&
      claimed->plane_name == "runtime-http-proxy:skills:plane:resolve",
    "skill resolution should claim ahead of recent bulk knowledge projection");
  std::filesystem::remove(db_path);
  std::cout << "ok: runtime-proxy-skills-priority\n";
}

void AgedRolloutCannotBeStarvedByRuntimeProxy() {
  const auto db_path = TempDbPath("naim-assignment-rollout-fairness-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments(
    {MakeAssignment("buildhost", "plane-rollout", "apply-node-state"),
     MakeAssignment("buildhost", "runtime-http-proxy:plane:chat")},
    "test deadline fairness");
  ExecSql(
    db_path,
    "UPDATE host_assignments SET updated_at=datetime('now', '-25 seconds') "
    "WHERE assignment_type='apply-node-state';");

  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(
    claimed.has_value() && claimed->assignment_type == "apply-node-state",
    "aged rollout should outrank a fresh runtime request");
  std::filesystem::remove(db_path);
  std::cout << "ok: aged-rollout-runtime-proxy-fairness\n";
}

void ExpiredRuntimeProxyPendingAssignmentsAreFailedBeforeClaim() {
  const auto db_path = TempDbPath("naim-assignment-expiry-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments(
    {MakeAssignment("buildhost", "runtime-http-proxy:webgateway:plane:old"),
     MakeAssignment("buildhost", "regular-plane", "desired-state-apply")},
    "test supersede");
  ExecSql(
    db_path,
    "UPDATE host_assignments "
    "SET updated_at = datetime('now', '-240 seconds') "
    "WHERE assignment_type = 'runtime-http-proxy';");

  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(claimed.has_value(), "expected a non-expired assignment");
  Expect(
    claimed->assignment_type == "desired-state-apply",
    "expired runtime proxy should not be claimed ahead of regular work");
  const auto proxy_assignments = store.LoadHostAssignments(
    std::optional<std::string>("buildhost"),
    std::optional<naim::HostAssignmentStatus>(naim::HostAssignmentStatus::Failed),
    std::optional<std::string>("runtime-http-proxy:webgateway:plane:old"));
  Expect(
    proxy_assignments.size() == 1,
    "expired runtime proxy should be marked failed");
  std::filesystem::remove(db_path);
  std::cout << "ok: runtime-proxy-expiry-before-claim\n";
}

void ExpiredClaimedAssignmentsAreRequeuedBeforeClaim() {
  const auto db_path = TempDbPath("naim-assignment-claimed-lease-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.EnqueueHostAssignments(
    {MakeAssignment("buildhost", "plane-a", "apply-node-state")},
    "test supersede");

  const auto first_claim = store.ClaimNextHostAssignment("buildhost");
  Expect(first_claim.has_value(), "expected first claim");
  Expect(first_claim->attempt_count == 1, "first claim should increment attempt count");
  ExecSql(
    db_path,
    "UPDATE host_assignments "
    "SET updated_at = datetime('now', '-120 seconds') "
    "WHERE id = " + std::to_string(first_claim->id) + ";");

  const auto retry_claim = store.ClaimNextHostAssignment("buildhost");
  Expect(retry_claim.has_value(), "expired claimed assignment should be requeued");
  Expect(
    retry_claim->id == first_claim->id,
    "retry should claim the same expired assignment");
  Expect(retry_claim->attempt_count == 2, "retry claim should increment attempt count");
  std::filesystem::remove(db_path);
  std::cout << "ok: claimed-assignment-lease-requeue\n";
}

void ExpiredClaimedAssignmentsFailAfterExhaustedAttempts() {
  const auto db_path = TempDbPath("naim-assignment-claimed-exhausted-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  auto assignment = MakeAssignment("buildhost", "plane-a", "apply-node-state");
  assignment.max_attempts = 1;
  store.EnqueueHostAssignments({assignment}, "test supersede");

  const auto first_claim = store.ClaimNextHostAssignment("buildhost");
  Expect(first_claim.has_value(), "expected first claim");
  ExecSql(
    db_path,
    "UPDATE host_assignments "
    "SET updated_at = datetime('now', '-120 seconds') "
    "WHERE id = " + std::to_string(first_claim->id) + ";");

  const auto retry_claim = store.ClaimNextHostAssignment("buildhost");
  Expect(!retry_claim.has_value(), "exhausted expired claim should not be requeued");
  const auto failed = store.LoadHostAssignments(
    std::optional<std::string>("buildhost"),
    std::optional<naim::HostAssignmentStatus>(naim::HostAssignmentStatus::Failed),
    std::optional<std::string>("plane-a"));
  Expect(failed.size() == 1, "exhausted expired claim should be marked failed");
  std::filesystem::remove(db_path);
  std::cout << "ok: claimed-assignment-lease-exhaustion\n";
}

void CompletedProxyAssignmentsCanReleasePayloads() {
  const auto db_path = TempDbPath("naim-assignment-proxy-compact-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  auto assignment = MakeAssignment(
    "buildhost",
    "runtime-http-proxy:skills:plane:request");
  assignment.desired_state_json = std::string(10000, 'a');
  assignment.progress_json = std::string(12000, 'b');
  store.EnqueueHostAssignments({assignment}, "test supersede");

  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(claimed.has_value(), "expected proxy assignment claim");
  Expect(
    !store.CompactCompletedProxyAssignmentPayload(claimed->id),
    "claimed proxy should not compact before completion");
  Expect(
    store.TransitionClaimedHostAssignment(
      claimed->id,
      naim::HostAssignmentStatus::Applied,
      "done"),
    "expected proxy transition to applied");
  Expect(
    store.CompactCompletedProxyAssignmentPayload(claimed->id),
    "completed proxy should compact payloads");

  const auto compacted = store.LoadHostAssignment(claimed->id);
  Expect(compacted.has_value(), "expected compacted assignment");
  Expect(
    compacted->desired_state_json.find("\"compacted\":true") != std::string::npos,
    "desired payload should be replaced with compact marker");
  Expect(
    compacted->progress_json.find("\"compacted\":true") != std::string::npos,
    "progress payload should be replaced with compact marker");
  Expect(
    compacted->desired_state_json.size() < 200,
    "compacted desired payload should be small");
  Expect(
    compacted->progress_json.size() < 200,
    "compacted progress payload should be small");
  std::filesystem::remove(db_path);
  std::cout << "ok: completed-proxy-payload-compaction\n";
}

// The caller no longer waits: no node may run the request, and the row keeps
// no body, also when a node holds it.
void AbandonedProxyAssignmentsKeepNoPayload() {
  const auto db_path = TempDbPath("naim-assignment-abandon-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  auto assignment = MakeAssignment("buildhost", "runtime-http-proxy:abandoned");
  assignment.desired_state_json = R"({"body":"private question"})";
  store.EnqueueHostAssignments({assignment, assignment}, "test");
  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(claimed.has_value(), "expected a claimed request");
  for (const auto& row : store.LoadHostAssignments(std::optional<std::string>("buildhost"))) {
    store.AbandonProxyAssignment(row.id, "timed out");
    const auto abandoned = store.LoadHostAssignment(row.id);
    Expect(abandoned->status == naim::HostAssignmentStatus::Superseded &&
               abandoned->status_message == "timed out" &&
               abandoned->desired_state_json.find("private") == std::string::npos,
           "an abandoned request must end without its body");
  }
  Expect(!store.ClaimNextHostAssignment("buildhost").has_value(),
         "a node must not get an abandoned request");
  std::filesystem::remove(db_path);
  std::cout << "ok: abandoned-proxy-assignment\n";
}

void TerminalProxyAssignmentsAreRetainedWithinBounds() {
  const auto db_path = TempDbPath("naim-assignment-retention-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  store.SaveRetention({.proxy_assignments = 100});
  std::vector<naim::HostAssignment> assignments;
  for (int index = 1; index <= 128; ++index) {
    assignments.push_back(MakeAssignment(
        "buildhost", "runtime-http-proxy:retention:" + std::to_string(index)));
  }
  store.EnqueueHostAssignments(assignments, "retention test");
  ExecSql(
      db_path,
      "UPDATE host_assignments SET status='applied', "
      "updated_at=datetime('now', '-2 days') WHERE id < 128;");
  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(claimed.has_value() && claimed->id == 128, "expected retention trigger assignment");
  Expect(
      store.TransitionClaimedHostAssignment(
          claimed->id, naim::HostAssignmentStatus::Applied, "done"),
      "retention trigger assignment should complete");
  const auto retained = store.LoadHostAssignments(
      std::optional<std::string>("buildhost"),
      std::optional<naim::HostAssignmentStatus>(naim::HostAssignmentStatus::Applied));
  Expect(retained.size() == 101, "proxy retention should keep the newest history and fresh item");
  std::filesystem::remove(db_path);
  std::cout << "ok: terminal-proxy-assignment-retention\n";
}

void CacheTrimHistoryIsShortForEachNode() {
  const auto db_path = TempDbPath("naim-cache-trim-history-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  std::vector<naim::HostAssignment> assignments;
  for (int index = 0; index < 120; ++index) {
    for (const std::string node : {"buildhost", "store01"}) {
      auto trim = MakeAssignment(node, "training-cache-trim:" + node,
                                 "model-training-cache-trim");
      trim.desired_generation = index + 1;
      assignments.push_back(trim);
    }
  }
  for (int index = 0; index < 15; ++index) {
    assignments.push_back(MakeAssignment(
        "buildhost", "training-storage-release:job-" + std::to_string(index),
        "model-training-workspace-release"));
  }
  assignments.push_back(MakeAssignment("buildhost", "history-trigger"));
  store.EnqueueHostAssignments(assignments, "history test");
  // Row 1 is active. Its age must not permit its removal.
  ExecSql(db_path, "UPDATE host_assignments SET status='applied' WHERE id "
                   "BETWEEN 2 AND 255;");
  ExecSql(db_path, "UPDATE host_assignments SET status='held' WHERE id=1;");
  const auto claimed = store.ClaimNextHostAssignment("buildhost");
  Expect(claimed.has_value() && claimed->id == 256,
         "expected the history trigger assignment");
  Expect(store.TransitionClaimedHostAssignment(
             claimed->id, naim::HostAssignmentStatus::Applied, "done"),
         "the history trigger should complete");
  for (const std::string node : {"buildhost", "store01"}) {
    const auto trims = store.LoadHostAssignments(
        std::optional<std::string>(node), std::nullopt,
        std::optional<std::string>("training-cache-trim:" + node));
    const std::size_t active = node == "buildhost" ? 1 : 0;
    Expect(trims.size() == 100 + active,
           "each node should keep 100 recent trims and its active work");
    int newest = 0;
    for (const auto &trim : trims) {
      newest = std::max(newest, trim.desired_generation);
    }
    Expect(newest == 120, "the newest trim must keep its generation");
  }
  std::size_t releases = 0;
  for (const auto &assignment : store.LoadHostAssignments("buildhost")) {
    releases +=
        assignment.assignment_type == "model-training-workspace-release";
  }
  Expect(releases == 15, "trim history must not remove release evidence");
  Expect(store.LoadHostAssignment(1).has_value(),
         "trim history must not remove active work");
  std::filesystem::remove(db_path);
  std::cout << "ok: cache-trim-history-is-short\n";
}

void FailedAssignmentRetryUsesItsOwnPlaneGeneration() {
  const auto db_path = TempDbPath("naim-assignment-plane-retry-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();

  naim::DesiredState target_plane;
  target_plane.plane_name = "plane-target";
  store.ReplaceDesiredState(target_plane, 41);
  naim::DesiredState newer_other_plane;
  newer_other_plane.plane_name = "plane-newer";
  store.ReplaceDesiredState(newer_other_plane, 20);
  ExecSql(
      db_path,
      "UPDATE planes SET created_at='2026-07-20 00:00:00' "
      "WHERE name='plane-target';"
      "UPDATE planes SET created_at='2026-07-20 00:01:00' "
      "WHERE name='plane-newer';");

  auto assignment = MakeAssignment("worker-a", "plane-target", "apply-node-state");
  assignment.desired_generation = 41;
  assignment.max_attempts = 1;
  store.EnqueueHostAssignments({assignment}, "plane-scoped retry test");
  const auto claimed = store.ClaimNextHostAssignment("worker-a");
  Expect(claimed.has_value(), "expected target-plane assignment claim");
  Expect(
      store.TransitionClaimedHostAssignment(
          claimed->id, naim::HostAssignmentStatus::Failed, "synthetic failure"),
      "expected target-plane assignment failure");

  const naim::controller::ControllerEventService event_service;
  const naim::controller::ControllerPrintService print_service;
  const naim::controller::AssignmentOrchestrationService service(
      event_service, print_service, "/tmp/naim-test-artifacts");
  Expect(
      service.RetryHostAssignment(std::cout, db_path.string(), claimed->id) == 0,
      "retry should compare against the assignment plane generation");
  const auto retried = store.LoadHostAssignment(claimed->id);
  Expect(
      retried.has_value() &&
          retried->status == naim::HostAssignmentStatus::Pending,
      "target-plane assignment should be requeued");

  std::filesystem::remove(db_path);
  std::cout << "ok: failed-assignment-retry-plane-generation\n";
}

void ControlOnlyClaimsKeepTrainingWorkPending() {
  const auto path = TempDbPath("naim-control-only-claim");
  naim::ControllerStore store(path.string());
  store.Initialize();
  store.EnqueueHostAssignments({
      MakeAssignment("compute", "training:files", "model-training-run"),
      MakeAssignment("compute", "training-control:stop", "model-training-control"),
      MakeAssignment("compute", "runtime-http-proxy:skills:request")});
  const auto first = store.ClaimNextHostAssignment("compute", true);
  Expect(first && first->assignment_type != "model-training-run",
         "a control-only claim consumed a Training launcher slot");
  const auto second = store.ClaimNextHostAssignment("compute", true);
  Expect(second && second->assignment_type != "model-training-run",
         "the second control-only claim consumed ordinary work");
  Expect(!store.ClaimNextHostAssignment("compute", true),
         "control-only polling claimed work while every launcher was busy");
  const auto work = store.ClaimNextHostAssignment("compute");
  Expect(work && work->assignment_type == "model-training-run" &&
             work->attempt_count == 1,
         "deferred work was lost or its attempt was consumed");
  store.EnqueueHostAssignments(
      {MakeAssignment("compute", "cleanup:old",
                      "model-training-workspace-release"),
       MakeAssignment("compute", "training:new", "model-training-run")});
  const auto ordinary = store.ClaimNextHostAssignment("compute", false, false);
  Expect(ordinary && ordinary->assignment_type == "model-training-run",
         "occupied maintenance slots blocked ordinary model admission");
  Expect(!store.ClaimNextHostAssignment("compute", false, false),
         "a disabled maintenance claim consumed cleanup work");
  const auto maintenance = store.ClaimNextHostAssignment("compute", true, true);
  Expect(maintenance &&
             maintenance->assignment_type ==
                 "model-training-workspace-release" &&
             maintenance->attempt_count == 1,
         "deferred maintenance lost its claim or consumed an attempt");
  store.EnqueueHostAssignments({MakeAssignment("compute", "cleanup:cache",
                                               "model-training-cache-trim")});
  Expect(!store.ClaimNextHostAssignment("compute", true, false),
         "cache maintenance consumed an occupied cleanup slot");
  const auto cache = store.ClaimNextHostAssignment("compute", true, true);
  Expect(cache && cache->assignment_type == "model-training-cache-trim",
         "busy compute launchers blocked an available cache maintenance slot");
  std::filesystem::remove(path);
  std::cout << "ok: control-only-assignment-claims\n";
}

// A worker with a running model download continues with other work. It
// does not claim a second download.
void RunningDownloadClaimsOnlyOtherWork() {
  const auto path = TempDbPath("naim-download-slot-claim");
  naim::ControllerStore store(path.string());
  store.Initialize();
  store.EnqueueHostAssignments(
      {MakeAssignment("storage", "model-library:second",
                      "model-library-download")});
  store.EnqueueHostAssignments(
      {MakeAssignment("storage", "main", "apply-node-state")});
  const auto plane = store.ClaimNextHostAssignment("storage", false, true, {}, false);
  Expect(plane && plane->assignment_type == "apply-node-state",
         "a running download blocked the plane update");
  Expect(!store.ClaimNextHostAssignment("storage", false, true, {}, false),
         "a worker with a running download claimed a second download");
  const auto download = store.ClaimNextHostAssignment("storage");
  Expect(download && download->assignment_type == "model-library-download" &&
             download->attempt_count == 1,
         "the waiting download was lost or its attempt was consumed");
  std::filesystem::remove(path);
  std::cout << "ok: running-download-claims-only-other-work\n";
}

void BusyPlaneClaimsOnlyOtherRuntimeRequests() {
  const auto path = TempDbPath("naim-busy-plane-claim");
  naim::ControllerStore store(path.string());
  store.Initialize();
  store.EnqueueHostAssignments({
      MakeAssignment("compute", "main", "apply-node-state"),
      MakeAssignment("compute", "training-control:stop",
                     "model-training-control"),
      MakeAssignment("compute", "runtime-http-proxy:skill-runner:main:request",
                     "runtime-http-proxy"),
      MakeAssignment("compute", "runtime-http-proxy:main:request",
                     "runtime-http-proxy"),
      MakeAssignment("compute", "runtime-http-proxy:skills:main--planner:one",
                     "runtime-http-proxy"),
      MakeAssignment("compute", "runtime-http-proxy:knowledge-vault:kv:two",
                     "runtime-http-proxy"),
  });
  std::vector<std::string> claimed;
  while (const auto request =
             store.ClaimNextHostAssignment("compute", true, false, "main"))
    claimed.push_back(request->plane_name);
  std::sort(claimed.begin(), claimed.end());
  Expect(claimed == std::vector<std::string>{
                        "runtime-http-proxy:knowledge-vault:kv:two",
                        "runtime-http-proxy:skills:main--planner:one"},
         "an update claimed other work, its own requests or a wrong plane");
  Expect(!store.ClaimNextHostAssignment("other", true, false, "main"),
         "a worker claimed the request of another node");
  // A service update has the same rule. Its requests stay in the queue.
  store.EnqueueHostAssignments(
      {MakeAssignment("compute", "runtime-http-proxy:knowledge-vault:kv:three",
                      "runtime-http-proxy")});
  const auto other = store.ClaimNextHostAssignment("compute", true, false,
                                                   "knowledge-vault:kv");
  Expect(other && other->plane_name.find(":main:") != std::string::npos,
         "a service update blocked another plane");
  store.ClaimNextHostAssignment("compute", true, false, "knowledge-vault:kv");
  Expect(!store.ClaimNextHostAssignment("compute", true, false,
                                        "knowledge-vault:kv"),
         "a service update claimed its own request");
  // After the update, the next normal claims can use all remaining work.
  int remaining = 0;
  while (const auto next = store.ClaimNextHostAssignment("compute")) {
    Expect(next->attempt_count == 1, "a waiting assignment used an attempt");
    ++remaining;
  }
  Expect(remaining == 3, "a waiting assignment was lost");
  std::filesystem::remove(path);
  std::cout << "ok: busy-plane-request-claims\n";
}

// A host assignment with a plane link gets the link key and the link address
// of the replica node; the stored state has neither.
void PlaneLinkGetsKeyAndAddress() {
  const auto db_path = TempDbPath("naim-plane-link-key-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();
  naim::RegisteredHostRecord host;
  host.node_name = "hpc2";
  host.registration_state = "registered";
  host.capabilities_json = R"({"link_address":"10.102.0.9","gpu_count":2})";
  store.UpsertRegisteredHost(host);

  naim::DesiredState state;
  state.plane_name = "link-plane";
  naim::NodeInventory node;
  node.name = "hpc2";
  state.nodes.push_back(node);
  naim::InstanceSpec replica;
  replica.name = "infer-link-plane-b";
  replica.role = naim::InstanceRole::Infer;
  replica.plane_name = state.plane_name;
  replica.node_name = "hpc2";
  state.instances.push_back(replica);
  state.plane_links.push_back({"infer-link-plane-b", "buildhost", "hpc2", 28694, "", ""});

  auto assignment = MakeAssignment("hpc2", state.plane_name, "apply-node-state");
  assignment.desired_state_json = naim::SerializeDesiredStateJson(state);
  store.EnqueueHostAssignments({assignment}, "plane link test");
  const auto assignments = store.LoadHostAssignments(
      std::optional<std::string>("hpc2"), std::nullopt,
      std::optional<std::string>(state.plane_name));
  Expect(assignments.size() == 1, "expected the plane link assignment");
  const auto assigned = naim::DeserializeDesiredStateJson(assignments.front().desired_state_json);
  const auto token = store.LoadPlaneRuntimeToken(state.plane_name);
  Expect(token.has_value() && assigned.plane_links.size() == 1 &&
             assigned.plane_links.front().key == naim::PlaneLinkKey(*token) &&
             assigned.plane_links.front().key != *token &&
             assigned.plane_links.front().to_address == "10.102.0.9",
         "a plane link must get the link key and the link address of its node");
  std::filesystem::remove(db_path);
  std::cout << "ok: plane-link-key-and-address\n";
}

void InteractionProxySecretIsPrivateStableAndRotatable() {
  const auto db_path = TempDbPath("naim-interaction-proxy-secret-test");
  naim::ControllerStore store(db_path.string());
  store.Initialize();

  naim::DesiredState state;
  state.plane_name = "secret-plane";
  naim::NodeInventory node;
  node.name = "buildhost";
  state.nodes.push_back(node);
  naim::InstanceSpec interaction;
  interaction.name = "interaction-secret-plane";
  interaction.role = naim::InstanceRole::Interaction;
  interaction.plane_name = state.plane_name;
  interaction.node_name = "buildhost";
  interaction.environment["NAIM_PLANE_RUNTIME_TOKEN"] =
      "legacy-derived-value";
  state.instances.push_back(interaction);
  // A skills instance needs an llm plane with a model in the stored state. It
  // gets the same variable as interaction (plane_runtime_token.cpp).
  naim::InstanceSpec runner = interaction;
  runner.environment.clear();
  runner.name = "skill-runner-secret-plane";
  runner.role = naim::InstanceRole::SkillRunner;
  runner.environment["NAIM_SKILL_RUNNER_TOKEN"] = "stale-runner-value";
  state.instances.push_back(runner);
  naim::InstanceSpec infer = runner;
  infer.environment.clear();
  infer.name = "infer-secret-plane";
  infer.role = naim::InstanceRole::Infer;
  state.instances.push_back(infer);
  store.ReplaceDesiredState(state, 1);

  const auto stored_state = store.LoadDesiredState(state.plane_name);
  Expect(stored_state.has_value(), "expected stored desired state");
  Expect(
      !naim::FindPlaneRuntimeToken(*stored_state).has_value(),
      "desired state must not expose the interaction proxy secret");

  auto assignment = MakeAssignment(
      "buildhost", state.plane_name, "apply-node-state");
  assignment.desired_state_json = naim::SerializeDesiredStateJson(state);
  store.EnqueueHostAssignments({assignment}, "secret injection test");
  const auto first_assignments = store.LoadHostAssignments(
      std::optional<std::string>("buildhost"),
      std::nullopt,
      std::optional<std::string>(state.plane_name));
  Expect(first_assignments.size() == 1, "expected first runtime assignment");
  const auto first_state = naim::DeserializeDesiredStateJson(
      first_assignments.front().desired_state_json);
  const auto first_token = naim::FindPlaneRuntimeToken(first_state);
  Expect(first_token.has_value(), "runtime assignment must contain a proxy secret");
  Expect(
      *first_token != "legacy-derived-value",
      "runtime assignment must replace a derived legacy token");
  Expect(
      *first_token == store.LoadOrCreatePlaneRuntimeToken(state.plane_name),
      "controller and runtime assignment must use the same proxy secret");
  for (const auto& instance : first_state.instances) {
    const auto& env = instance.environment;
    if (instance.role == naim::InstanceRole::SkillRunner) {
      Expect(env.at("NAIM_SKILL_RUNNER_TOKEN") == *first_token &&
                 env.count("NAIM_PLANE_RUNTIME_TOKEN") == 0,
             "the skill runner must get the plane token as its service token");
    } else if (instance.role == naim::InstanceRole::Infer) {
      Expect(env.count("NAIM_PLANE_RUNTIME_TOKEN") == 0 &&
                 env.count("NAIM_SKILL_RUNNER_TOKEN") == 0,
             "model instances must not get the plane token");
    } else {
      Expect(env.at("NAIM_PLANE_RUNTIME_TOKEN") == *first_token,
             "interaction must get the plane token");
    }
  }
  Expect(store.LoadPlaneRuntimeToken(state.plane_name) == first_token &&
             !store.LoadPlaneRuntimeToken("missing-plane").has_value(),
         "the controller must read the plane token without creating one");
  Expect(naim::PlaneRuntimeTokenMatches(*first_token, *first_token) &&
             !naim::PlaneRuntimeTokenMatches(first_token->substr(1), *first_token) &&
             !naim::PlaneRuntimeTokenMatches("", "") &&
             !naim::PlaneRuntimeTokenMatches(std::string(first_token->size(), 'x'),
                                             *first_token),
         "the plane token compare must match only the same token");

  assignment.desired_generation = 2;
  store.EnqueueHostAssignments({assignment}, "stable secret test");
  const auto stable_assignments = store.LoadHostAssignments(
      std::optional<std::string>("buildhost"),
      std::nullopt,
      std::optional<std::string>(state.plane_name));
  const auto stable_state = naim::DeserializeDesiredStateJson(
      stable_assignments.back().desired_state_json);
  Expect(
      naim::FindPlaneRuntimeToken(stable_state) == first_token,
      "proxy secret must stay stable until an explicit rotation");

  const std::string rotated_token =
      store.RotatePlaneRuntimeToken(state.plane_name);
  Expect(rotated_token != *first_token, "rotation must replace the proxy secret");
  assignment.desired_generation = 3;
  store.EnqueueHostAssignments({assignment}, "rotated secret test");
  const auto rotated_assignments = store.LoadHostAssignments(
      std::optional<std::string>("buildhost"),
      std::nullopt,
      std::optional<std::string>(state.plane_name));
  const auto rotated_state = naim::DeserializeDesiredStateJson(
      rotated_assignments.back().desired_state_json);
  Expect(
      naim::FindPlaneRuntimeToken(rotated_state) ==
          std::optional<std::string>(rotated_token),
      "new runtime assignments must use the rotated proxy secret");

  store.DeletePlane(state.plane_name);
  Expect(
      store.LoadOrCreatePlaneRuntimeToken(state.plane_name) !=
          rotated_token,
      "plane deletion must revoke the stored proxy secret");

  std::filesystem::remove(db_path);
  std::cout << "ok: interaction-proxy-secret-lifecycle\n";
}

}  // namespace

int assignment_repository_tests() {
  HeldTrainingAssignmentsDoNotExecuteOrBlockOtherWork();
  PlaneAssignmentHistoryUsesAnOrderedLookup();
  LeaseRenewalPreservesProgressAndClaim();
  ExplicitFinalizationReplacesPublicationRetry();
  EmptyAssignmentClaimDoesNotStartWriteTransaction();
  RuntimeProxyInteractionClaimsAheadOfWebGatewayStatus();
  RuntimeProxyInteractionClaimsAheadOfFreshRollout();
  RuntimeProxySkillsClaimsAheadOfBulkKnowledge();
  AgedRolloutCannotBeStarvedByRuntimeProxy();
  ExpiredRuntimeProxyPendingAssignmentsAreFailedBeforeClaim();
  ExpiredClaimedAssignmentsAreRequeuedBeforeClaim();
  ExpiredClaimedAssignmentsFailAfterExhaustedAttempts();
  CompletedProxyAssignmentsCanReleasePayloads();
  AbandonedProxyAssignmentsKeepNoPayload();
  TerminalProxyAssignmentsAreRetainedWithinBounds();
  CacheTrimHistoryIsShortForEachNode();
  FailedAssignmentRetryUsesItsOwnPlaneGeneration();
  ControlOnlyClaimsKeepTrainingWorkPending();
  RunningDownloadClaimsOnlyOtherWork();
  BusyPlaneClaimsOnlyOtherRuntimeRequests();
  InteractionProxySecretIsPrivateStableAndRotatable();
  PlaneLinkGetsKeyAndAddress();
  return 0;
}

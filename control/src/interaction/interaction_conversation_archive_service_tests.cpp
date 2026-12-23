#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include <sqlite3.h>
#include <zstd.h>

#include "naim/control/interaction/interaction_conversation_archive_service.h"
#include "naim/control/interaction/interaction_conversation_payload_builder.h"
#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/interaction_owner_removal.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

namespace {

using nlohmann::json;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

std::filesystem::path MakeTempRoot(const std::string& name) {
  const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
  return std::filesystem::temp_directory_path() /
         ("naim-" + name + "-" + std::to_string(stamp));
}

std::string CompressStringZstd(const std::string& input) {
  std::string output(ZSTD_compressBound(input.size()), '\0');
  const std::size_t compressed_size = ZSTD_compress(
      output.data(),
      output.size(),
      input.data(),
      input.size(),
      3);
  if (ZSTD_isError(compressed_size) != 0) {
    throw std::runtime_error("failed to compress archive payload");
  }
  output.resize(compressed_size);
  return output;
}

void WriteBinaryFile(const std::filesystem::path& path, const std::string& contents) {
  std::filesystem::create_directories(path.parent_path());
  std::ofstream output(path, std::ios::binary);
  output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
  if (!output.good()) {
    throw std::runtime_error("failed to write archive test file");
  }
}

void ExecuteSql(const std::string& db_path, const std::string& sql) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
    sqlite3_close(db);
    throw std::runtime_error("failed to open sqlite db for archive test");
  }
  char* error_message = nullptr;
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error_message);
  const std::string error =
      error_message != nullptr ? std::string(error_message) : std::string{};
  sqlite3_free(error_message);
  sqlite3_close(db);
  if (rc != SQLITE_OK) {
    throw std::runtime_error("failed to set up archive test: " + error);
  }
}

void InsertPlane(const std::string& db_path, const std::string& plane_name) {
  ExecuteSql(db_path,
             "INSERT INTO planes(name, shared_disk_name, state) VALUES('" + plane_name +
                 "', '" + plane_name + "-shared', 'running');");
}

void TestArchivesInactiveSessions() {
  const auto root = MakeTempRoot("interaction-archive");
  std::filesystem::create_directories(root);
  const auto cleanup = [&]() { std::filesystem::remove_all(root); };
  try {
    const std::string db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    InsertPlane(db_path, "plane-a");
    const auto user = store.CreateBootstrapAdmin("archive-user");

    naim::InteractionSessionRecord session;
    session.session_id = "session-1";
    session.plane_name = "plane-a";
    session.owner_kind = "user";
    session.owner_user_id = user.id;
    session.state = "active";
    session.last_used_at = "2020-01-01 00:00:00";
    session.created_at = "2020-01-01 00:00:00";
    session.updated_at = "2020-01-01 00:00:00";
    store.UpsertInteractionSession(session);
    store.ReplaceInteractionMessages(
        session.session_id,
        {naim::InteractionMessageRecord{
            session.session_id,
            0,
            "user",
            "user",
            R"({"role":"user","content":"hello"})",
            "{}",
            "2020-01-01 00:00:00",
        },
         naim::InteractionMessageRecord{
             session.session_id,
             1,
             "user",
             "user",
             R"({"role":"user","content":"Покажи количество моих сообщений"})",
             "{}",
             "2020-01-01 00:00:01",
         }});
    store.ReplaceInteractionSummaries(
        session.session_id,
        {naim::InteractionSummaryRecord{
            0,
            session.session_id,
            0,
            0,
            R"({"session_goal":"goal"})",
            "2020-01-01 00:00:00",
        }});

    const naim::controller::InteractionConversationArchiveService archive_service;
    archive_service.MaybeArchiveInactiveSessions(db_path);

    const auto archived = store.LoadInteractionSessionForOwner(
        "plane-a", "session-1", "user", user.id);
    Expect(archived.has_value(), "archived session should remain queryable");
    naim::controller::InteractionConversationPrincipal principal;
    principal.owner_kind = "user";
    principal.owner_user_id = user.id;
    const auto search = naim::controller::InteractionConversationService()
        .SearchMessagesPayload(db_path, "plane-a", principal, "hello", 20);
    Expect(search.at("matches").size() == 1 &&
               search.at("matches").at(0).at("archived") == true,
           "owner-scoped search should find archived source messages without restoring them");
    const auto folded_search = naim::controller::InteractionConversationService()
        .SearchMessagesPayload(db_path, "plane-a", principal,
                               "покажи количество моих сообщений", 20);
    Expect(folded_search.at("matches").size() == 1 &&
               folded_search.at("matches").at(0).at("archived") == true,
           "archived conversation search did not fold Unicode case");
    Expect(archived->state == "archived", "inactive session should become archived");
    Expect(!archived->archive_path.empty(), "archived session should store archive path");
    Expect(std::filesystem::exists(archived->archive_path),
           "archive file should be written");
    Expect(store.LoadInteractionMessages(session.session_id).empty(),
           "archived session should clear live messages");
    Expect(store.LoadInteractionSummaries(session.session_id).empty(),
           "archived session should clear live summaries");
    std::cout << "ok: interaction-conversation-archive-archives-inactive-session" << '\n';
    cleanup();
  } catch (...) {
    cleanup();
    throw;
  }
}

void TestEachDatabaseHasItsSweep() {
  const TestFolder folder{"archive-sweep"};
  const naim::controller::InteractionConversationArchiveService service;
  const auto add = [](naim::ControllerStore& store, const std::string& id) {
    naim::InteractionSessionRecord session;
    session.session_id = id;
    session.plane_name = "plane-a";
    session.owner_kind = "user";
    session.owner_user_id = store.LoadUserByUsername("archive-user")->id;
    session.state = "active";
    session.last_used_at = session.created_at = session.updated_at = "2020-01-01 00:00:00";
    store.UpsertInteractionSession(session);
  };
  const auto state = [](naim::ControllerStore& store, const std::string& id) {
    return store
        .LoadInteractionSessionForOwner("plane-a", id, "user",
                                        store.LoadUserByUsername("archive-user")->id)
        ->state;
  };
  for (const auto* name : {"first", "second"}) {
    std::filesystem::create_directories(folder.path / name);
    const auto db_path = (folder.path / name / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    InsertPlane(db_path, "plane-a");
    store.CreateBootstrapAdmin("archive-user");
    add(store, "one");
    service.MaybeArchiveInactiveSessions(db_path);
    Expect(state(store, "one") == "archived",
           std::string("the sweep of another database stops the sweep of ") + name);
    add(store, "two");
    service.MaybeArchiveInactiveSessions(db_path);
    Expect(state(store, "two") == "active", "a second sweep starts at once");
  }
}

void TestRestoresArchivedSession() {
  const auto root = MakeTempRoot("interaction-restore");
  std::filesystem::create_directories(root);
  const auto cleanup = [&]() { std::filesystem::remove_all(root); };
  try {
    const std::string db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    InsertPlane(db_path, "plane-b");
    const auto user = store.CreateBootstrapAdmin("restore-user");

    const naim::controller::InteractionConversationPayloadBuilder payload_builder;
    const std::filesystem::path archive_path =
        root / "interaction-archives" / "plane-b" / "session-2.json.zst";
    const json archive_payload{
        {"session",
         json{
             {"session_id", "session-2"},
             {"plane_name", "plane-b"},
             {"owner_kind", "user"},
             {"owner_user_id", user.id},
             {"auth_session_kind", "user"},
             {"created_at", "2020-01-01 00:00:00"},
             {"updated_at", "2020-01-01 00:00:00"},
             {"context_state", json{{"browsing_mode", "enabled"}}},
             {"latest_prompt_tokens", 3},
             {"estimated_context_tokens", 7},
             {"compression_state", "compressed"},
             {"version", 1},
         }},
        {"messages",
         json::array({json{{"role", "user"}, {"content", "restored-message"}}})},
        {"summaries",
         json::array({json{
             {"turn_range_start", 0},
             {"turn_range_end", 0},
             {"summary", json{{"session_goal", "goal"}}},
             {"created_at", "2020-01-01 00:00:00"},
         }})},
    };
    const std::string compressed =
        CompressStringZstd(payload_builder.JsonString(archive_payload));
    WriteBinaryFile(archive_path, compressed);

    naim::InteractionSessionRecord archived_session;
    archived_session.session_id = "session-2";
    archived_session.plane_name = "plane-b";
    archived_session.owner_kind = "user";
    archived_session.owner_user_id = user.id;
    archived_session.auth_session_kind = "user";
    archived_session.state = "archived";
    archived_session.last_used_at = "2020-01-02 00:00:00";
    archived_session.archived_at = "2020-01-02 00:00:00";
    archived_session.archive_path = archive_path.string();
    archived_session.archive_codec = "zstd";
    archived_session.archive_sha256 = naim::ComputeSha256Hex(compressed);
    archived_session.context_state_json =
        payload_builder.JsonString(json{{"browsing_mode", "enabled"}});
    archived_session.latest_prompt_tokens = 3;
    archived_session.estimated_context_tokens = 7;
    archived_session.compression_state = "compressed";
    archived_session.version = 7;
    archived_session.created_at = "2020-01-01 00:00:00";
    archived_session.updated_at = "2020-01-02 00:00:00";
    store.UpsertInteractionSession(archived_session);

    store.UpsertInteractionArchive(naim::InteractionArchiveRecord{
        "session-2",
        "plane-b",
        "user",
        user.id,
        archive_path.string(),
        "zstd",
        archived_session.archive_sha256,
        "2020-01-02 00:00:00",
        "archived",
        "2020-01-02 00:00:00",
        "2020-01-02 00:00:00",
    });

    const naim::controller::InteractionConversationArchiveService archive_service;
    ExecuteSql(db_path, R"SQL(
      CREATE TRIGGER reject_restore BEFORE UPDATE ON interaction_archives
      WHEN NEW.session_id = 'session-2' AND NEW.restore_state = 'restored'
      BEGIN
        SELECT RAISE(ABORT, 'test restore update failure');
      END;
    )SQL");
    const auto restore_failure = archive_service.RestoreArchivedSession(
        store, "plane-b", "session-2", "user", user.id);
    Expect(restore_failure.has_value() && restore_failure->code == "session_restore_failed",
           "a SQLite error must fail the restore");
    const auto after_failure = store.LoadInteractionSessionForOwner(
        "plane-b", "session-2", "user", user.id);
    Expect(after_failure.has_value() && after_failure->state == "archived" &&
               after_failure->version == archived_session.version,
           "a failed restore must preserve the archived session and version");
    Expect(store.LoadInteractionMessages("session-2").empty() &&
               store.LoadInteractionSummaries("session-2").empty(),
           "a failed restore must roll back live messages and summaries");
    const auto archive_after_failure = store.LoadInteractionArchiveForOwner(
        "plane-b", "session-2", "user", user.id);
    Expect(archive_after_failure.has_value() &&
               archive_after_failure->restore_state == "archived" &&
               std::filesystem::is_regular_file(archive_path),
           "a failed restore must leave the archive ready for retry");
    ExecuteSql(db_path, "DROP TRIGGER reject_restore;");

    const auto error =
        archive_service.RestoreArchivedSession(
            store, "plane-b", "session-2", "user", user.id);
    Expect(!error.has_value(), "restore should succeed for valid archive");

    const auto restored = store.LoadInteractionSessionForOwner(
        "plane-b", "session-2", "user", user.id);
    Expect(restored.has_value(), "restore should recreate active session");
    Expect(restored->state == "active", "restored session should be active");
    Expect(restored->version == archived_session.version + 1,
           "restore must increment the archived database version");
    const auto duplicate = archive_service.RestoreArchivedSession(
        store, "plane-b", "session-2", "user", user.id);
    Expect(duplicate && duplicate->code == "session_conflict" &&
               store.LoadInteractionSessionForOwner("plane-b", "session-2", "user", user.id)
                   .value().version == restored->version,
           "a second restore must not replace an active conversation");
    const auto restored_archive = store.LoadInteractionArchiveForOwner(
        "plane-b", "session-2", "user", user.id);
    Expect(restored_archive.has_value() && restored_archive->restore_state == "restored",
           "a successful restore must update the archive record");
    Expect(store.LoadInteractionMessages("session-2").size() == 1,
           "restore should repopulate messages");
    Expect(store.LoadInteractionSummaries("session-2").size() == 1,
           "restore should repopulate summaries");
    std::cout << "ok: interaction-conversation-archive-restores-session" << '\n';
    cleanup();
  } catch (...) {
    cleanup();
    throw;
  }
}

void TestConversationSearchRespectsOwner() {
  const auto root = MakeTempRoot("interaction-search");
  std::filesystem::create_directories(root);
  try {
    const std::string db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    InsertPlane(db_path, "plane-a");
    for (const auto& owner : {"service_account:a", "service_account:b"}) {
      naim::InteractionSessionRecord session;
      session.session_id = std::string(owner);
      session.plane_name = "plane-a";
      session.owner_kind = owner;
      session.state = "active";
      session.created_at = "2026-01-01 00:00:00";
      session.updated_at = session.created_at;
      store.UpsertInteractionSession(session);
      store.ReplaceInteractionMessages(session.session_id,
          {naim::InteractionMessageRecord{session.session_id, 0, "user", "user",
              R"({"role":"user","content":"private report 100% ready. Покажи количество моих сообщений"})",
              "{}", session.created_at}});
    }
    const auto owned = store.LoadInteractionSessionsForOwner(
        "plane-a", "service_account:a", std::nullopt);
    Expect(owned.size() == 1, "service owner must see only its session");
    const auto matches = store.SearchInteractionMessagesForOwner(
        "plane-a", "service_account:a", std::nullopt, "100%", 20);
    Expect(matches.size() == 1 && matches.front().session_id == "service_account:a",
           "search must match literal text and stay inside the authenticated owner");
    const auto wildcard = store.SearchInteractionMessagesForOwner(
        "plane-a", "service_account:a", std::nullopt, "%", 20);
    Expect(wildcard.size() == 1, "wildcard characters must be treated as literal query text");
    const auto folded = store.SearchInteractionMessagesForOwner(
        "plane-a", "service_account:a", std::nullopt,
        "покажи количество моих сообщений", 20);
    Expect(folded.size() == 1 && folded.front().session_id == "service_account:a",
           "active conversation search did not fold Unicode case or keep owner scope");
    std::filesystem::remove_all(root);
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
}

void TestExternalSubjectBindingIsScoped() {
  const auto root = MakeTempRoot("interaction-subject-binding");
  std::filesystem::create_directories(root);
  try {
    const std::string db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    InsertPlane(db_path, "plane-a");
    naim::UserRecord user;
    user.id = 0;
    user.role = "service";
    for (const auto& id : {"service-a", "service-b"}) {
      naim::ServiceAccountRecord account;
      account.id = id;
      account.name = id;
      account.token_hash = naim::ComputeSha256Hex(id);
      account.owner_user_id = 0;
      account.scopes_json = R"(["plane:access","subject:access"])";
      account.expires_at = "2099-12-31 23:59:59";
      store.UpsertServiceAccount(account);
    }
    const auto resolve = [&](const std::string& service_id,
                             const std::string& subject_id) {
      naim::AuthSessionRecord session;
      session.session_kind = "service";
      session.principal_id = service_id;
      return naim::controller::ResolveInteractionSubjectPrincipal(
          store, std::make_pair(user, session), "plane-a", subject_id);
    };
    const auto first = resolve("service-a", "user-1");
    const auto second = resolve("service-a", "user-2");
    const auto other_service = resolve("service-b", "user-1");
    Expect(first.has_value() && second.has_value() && other_service.has_value(),
           "authorized service accounts should bind external subjects");
    naim::AuthSessionRecord missing_subject_session;
    missing_subject_session.session_kind = "service";
    missing_subject_session.principal_id = "service-a";
    Expect(!naim::controller::ResolveInteractionRequestPrincipal(
                store, std::make_pair(user, missing_subject_session), "plane-a", "")
                .has_value(),
           "subject-scoped integration must not create shared conversation history");
    Expect(first->owner_kind != second->owner_kind &&
               first->owner_kind != other_service->owner_kind &&
               first->owner_kind.find("user-1") == std::string::npos,
           "subject owner must separate services and users without storing raw IDs");
    const auto hash = naim::ComputeSha256Hex("plane-a:service-a:user-1");
    Expect(store.HasInteractionSubjectBinding("plane-a", "service-a", hash) &&
               !store.HasInteractionSubjectBinding("plane-a", "service-c", hash),
           "binding lookup must be scoped to the authenticated integration");
    auto forbidden = *store.LoadServiceAccountById("service-a");
    forbidden.scopes_json = R"(["plane:access"])";
    store.UpsertServiceAccount(forbidden);
    Expect(!resolve("service-a", "user-3").has_value(),
           "service account without subject:access must not bind users");
    std::filesystem::remove_all(root);
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
}

void InsertConversation(naim::ControllerStore& store,
                        const std::string& session_id,
                        const std::string& plane_name,
                        const std::string& owner_kind,
                        const std::optional<int>& owner_user_id,
                        const std::string& archive_path = "") {
  const std::string now = "2026-01-01 00:00:00";
  naim::InteractionSessionRecord session;
  session.session_id = session_id;
  session.plane_name = plane_name;
  session.owner_kind = owner_kind;
  session.owner_user_id = owner_user_id;
  session.archive_path = archive_path;
  session.last_used_at = now;
  session.created_at = now;
  session.updated_at = now;
  store.UpsertInteractionSession(session);
  store.ReplaceInteractionMessages(
      session_id,
      {naim::InteractionMessageRecord{
           session_id, 0, "user", "user", R"({"content":"a"})", "{}", now},
       naim::InteractionMessageRecord{
           session_id, 1, "assistant", "assistant", R"({"content":"b"})", "{}", now}});
  store.ReplaceInteractionSummaries(
      session_id,
      {naim::InteractionSummaryRecord{0, session_id, 0, 0, "{}", now}});
  if (!archive_path.empty()) {
    store.UpsertInteractionArchive(naim::InteractionArchiveRecord{
        session_id, plane_name, owner_kind, owner_user_id, archive_path,
        "zstd", "", now, "restored", now, now});
  }
}

void TestArchiveSweepContinuesAfterFailures() {
  namespace fs = std::filesystem;
  const TestFolder folder{"archive-sweep-failures"};
  const auto db_path = folder.DatabasePath();
  naim::ControllerStore store(db_path);
  store.Initialize();
  InsertPlane(db_path, "plane-a");
  const auto user = store.CreateBootstrapAdmin("archive-user");
  for (const auto* id : {"write-failure", "publish-failure", "success"}) {
    InsertConversation(store, id, "plane-a", "user", user.id);
  }
  ExecuteSql(db_path, R"SQL(
    UPDATE interaction_sessions
    SET last_used_at = CASE session_id
      WHEN 'write-failure' THEN '2020-01-01 00:00:00'
      WHEN 'publish-failure' THEN '2020-01-02 00:00:00'
      ELSE '2020-01-03 00:00:00' END;
    CREATE TRIGGER reject_archive BEFORE INSERT ON interaction_archives
    WHEN NEW.session_id = 'write-failure'
    BEGIN
      SELECT RAISE(ABORT, 'test archive insert failure');
    END;
  )SQL");
  const auto archive_root = folder.path / "interaction-archives" / "plane-a";
  const auto blocked_path = archive_root / "publish-failure.json.zst";
  WriteBinaryFile(blocked_path / "existing-file", "keep");

  const naim::controller::InteractionConversationArchiveService service;
  service.MaybeArchiveInactiveSessions(db_path);

  for (const auto* id : {"write-failure", "publish-failure"}) {
    const auto session = store.LoadInteractionSessionForOwner("plane-a", id, "user", user.id);
    Expect(session.has_value() && session->state == "active" && session->version == 1 &&
               session->archive_path.empty(),
           std::string("failed archive must preserve the active session and version: ") + id);
    Expect(store.LoadInteractionMessages(id).size() == 2 &&
               store.LoadInteractionSummaries(id).size() == 1,
           std::string("failed archive must preserve messages and summaries: ") + id);
    Expect(!store.LoadInteractionArchiveForOwner("plane-a", id, "user", user.id).has_value(),
           std::string("failed archive must roll back the archive record: ") + id);
  }
  Expect(!fs::exists(archive_root / "write-failure.json.zst"),
         "a SQLite failure must not publish the archive file");
  Expect(fs::is_regular_file(blocked_path / "existing-file"),
         "a failed publication must leave the existing destination intact");

  const auto archived = store.LoadInteractionSessionForOwner("plane-a", "success", "user", user.id);
  const auto record = store.LoadInteractionArchiveForOwner("plane-a", "success", "user", user.id);
  Expect(archived.has_value() && archived->state == "archived" &&
             record.has_value() && fs::is_regular_file(record->archive_path),
         "the sweep must archive later sessions after both failures");
  Expect(store.LoadInteractionMessages("success").empty() &&
             store.LoadInteractionSummaries("success").empty(),
         "a successful archive must clear its live rows");
}

void TestArchiveSweepRotatesPastOldFailures() {
  const TestFolder folder{"archive-sweep-rotation"};
  const auto db_path = folder.DatabasePath();
  naim::ControllerStore store(db_path);
  store.Initialize();
  InsertPlane(db_path, "plane-a");
  const auto user = store.CreateBootstrapAdmin("archive-user");

  std::vector<std::string> failed_ids;
  for (int i = 0; i < 8; ++i) {
    failed_ids.push_back("broken-" + std::to_string(i));
    InsertConversation(store, failed_ids.back(), "plane-a", "user", user.id);
  }
  InsertConversation(store, "same-time", "plane-a", "user", user.id);
  InsertConversation(store, "younger", "plane-a", "user", user.id);
  InsertConversation(store, "no-last-used-at", "plane-a", "user", user.id);
  ExecuteSql(db_path, R"SQL(
    UPDATE interaction_sessions SET last_used_at =
      CASE WHEN session_id = 'younger' THEN '2020-01-02 00:00:00'
           WHEN session_id = 'no-last-used-at' THEN ''
           ELSE '2020-01-01 00:00:00' END;
    CREATE TRIGGER reject_old_archives BEFORE INSERT ON interaction_archives
    WHEN NEW.session_id LIKE 'broken-%'
    BEGIN
      SELECT RAISE(ABORT, 'test archive insert failure');
    END;
  )SQL");

  const auto state = [&](const std::string& id) {
    const auto session = store.LoadInteractionSessionForOwner("plane-a", id, "user", user.id);
    Expect(session.has_value(), "the sweep must preserve the session record");
    return session->state;
  };
  const naim::controller::InteractionConversationArchiveService service(std::chrono::seconds{0});
  service.MaybeArchiveInactiveSessions(db_path);
  Expect(state("same-time") == "active" && state("younger") == "active",
         "the first sweep must stop after eight failed archives");

  service.MaybeArchiveInactiveSessions(db_path);
  Expect(state("same-time") == "archived" && state("younger") == "archived",
         "the next sweep must reach rows beyond the cursor, including equal timestamps");
  for (const auto& id : failed_ids) {
    Expect(state(id) == "active", "a failed archive must keep the original session");
  }

  ExecuteSql(db_path, "DROP TRIGGER reject_old_archives;");
  service.MaybeArchiveInactiveSessions(db_path);
  for (const auto& id : failed_ids) {
    Expect(state(id) == "archived", "the sweep must wrap and retry sessions");
  }
  Expect(state("no-last-used-at") == "active",
         "the sweep must ignore sessions without a last-used timestamp");
}

void TestRemovesOnlyConversationsOfOneOwnerInOnePlane() {
  const auto root = MakeTempRoot("interaction-owner-removal");
  std::filesystem::create_directories(root);
  try {
    const std::string db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    InsertPlane(db_path, "plane-a");
    InsertPlane(db_path, "plane-b");
    const auto user = store.CreateBootstrapAdmin("removal-user");
    const std::string owner = "service_account:sa-1";
    const auto archive =
        (root / "interaction-archives" / "plane-a" / "target-2.json.zst").string();
    InsertConversation(store, "target-1", "plane-a", owner, std::nullopt);
    InsertConversation(store, "target-2", "plane-a", owner, std::nullopt, archive);
    struct Other {
      std::string session_id;
      std::string plane_name;
      std::string owner_kind;
      std::optional<int> owner_user_id;
    };
    const std::vector<Other> others{
        {"other-plane", "plane-b", owner, std::nullopt},
        {"other-service", "plane-a", "service_account:sa-10", std::nullopt},
        {"subject", "plane-a", "external_subject:sa-1:hash", std::nullopt},
        {"secured", "plane-a", "secured_connection:sa-1", std::nullopt},
        {"user", "plane-a", "user", user.id},
        {"owner-with-user", "plane-a", owner, user.id},
    };
    for (const auto& item : others) {
      InsertConversation(
          store, item.session_id, item.plane_name, item.owner_kind, item.owner_user_id);
    }
    const auto expect_counts = [&](int sessions, int messages, int summaries,
                                   int archives, const std::string& message) {
      const auto counts =
          store.CountInteractionDataForOwner("plane-a", owner, std::nullopt);
      Expect(counts.sessions == sessions && counts.messages == messages &&
                 counts.summaries == summaries && counts.archives == archives,
             message);
    };
    expect_counts(2, 4, 2, 1, "the counts must include only the selected owner and plane");

    for (const int expected : {1, 3}) {
      bool refused = false;
      try {
        store.BeginInteractionOwnerRemoval("plane-a", owner, std::nullopt, expected);
      } catch (const std::exception&) {
        refused = true;
      }
      Expect(refused, "a different number of sessions must be refused");
      expect_counts(2, 4, 2, 1, "a refused removal must not change the data");
    }
    {
      const auto removal =
          store.BeginInteractionOwnerRemoval("plane-a", owner, std::nullopt, 2);
      store.InsertAuthAuditEvent({0, "test.rollback", "success", 0, "", "test", "{}", ""});
      expect_counts(0, 0, 0, 0, "the transaction must delete the conversations");
    }
    expect_counts(2, 4, 2, 1, "a removal without a commit must restore the data");
    Expect(store.LoadAuthAuditEvents().empty(),
           "the rollback must include the audit event");

    {
      const auto removal =
          store.BeginInteractionOwnerRemoval("plane-a", owner, std::nullopt, 2);
      const auto& counts = removal->counts();
      Expect(counts.sessions == 2 && counts.messages == 4 && counts.summaries == 2 &&
                 counts.archives == 1,
             "the removal must contain the deleted counts");
      const auto& sessions = removal->sessions();
      Expect(sessions.size() == 2 && sessions[0].session_id == "target-1" &&
                 sessions[0].paths.empty(),
             "a session without an archive must stay in the list");
      Expect(sessions[1].session_id == "target-2" &&
                 sessions[1].paths == std::vector<std::string>{archive, archive},
             "the removal must contain the paths from both tables");
      removal->Commit();
      bool refused = false;
      try {
        removal->Commit();
      } catch (const std::logic_error&) {
        refused = true;
      }
      Expect(refused, "a second commit must be refused");
    }
    expect_counts(0, 0, 0, 0, "the selected conversations must be deleted");
    for (const std::string session_id : {"target-1", "target-2"}) {
      Expect(store.LoadInteractionMessages(session_id).empty() &&
                 store.LoadInteractionSummaries(session_id).empty(),
             "the messages and summaries must not stay");
      Expect(!store.LoadInteractionArchiveForOwner(
                       "plane-a", session_id, owner, std::nullopt)
                  .has_value(),
             "the archive record must not stay");
    }
    for (const auto& item : others) {
      Expect(store.LoadInteractionSessionForOwner(
                       item.plane_name, item.session_id, item.owner_kind,
                       item.owner_user_id)
                     .has_value() &&
                 store.LoadInteractionMessages(item.session_id).size() == 2 &&
                 store.LoadInteractionSummaries(item.session_id).size() == 1,
             "conversation '" + item.session_id + "' must not change");
    }
    std::cout << "ok: interaction-owner-removal-keeps-other-conversations" << '\n';
    std::filesystem::remove_all(root);
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
}

void TestRemovesOnlySafeArchiveFiles() {
  namespace fs = std::filesystem;
  const auto root = MakeTempRoot("interaction-archive-removal");
  fs::create_directories(root);
  try {
    const std::string db_path = (root / "controller.sqlite").string();
    const fs::path folder = root / "interaction-archives" / "plane-a";
    const fs::path first = folder / "session-1.json.zst";
    const fs::path second = folder / "session-2.json.zst";
    const fs::path outside = root / "outside" / "session-2.json.zst";
    const fs::path other_plane =
        root / "interaction-archives" / "plane-b" / "session-2.json.zst";
    const naim::controller::InteractionConversationArchiveService service;
    const auto reset = [&]() {
      fs::remove_all(root / "interaction-archives");
      for (const auto& file : {first, second, outside, other_plane}) {
        WriteBinaryFile(file, "data");
      }
    };
    const auto expect_refused =
        [&](const std::string& plane_name,
            const std::vector<naim::InteractionSessionArchivePaths>& sessions,
            const std::string& message) {
          bool refused = false;
          try {
            service.RemoveArchiveFiles(db_path, plane_name, sessions);
          } catch (const std::exception&) {
            refused = true;
          }
          Expect(refused, message);
          Expect(fs::exists(outside) && fs::exists(other_plane),
                 message + ": a file outside the plane folder was removed");
        };

    reset();
    // The first session is valid. Its file must stay if the second path is unsafe.
    const naim::InteractionSessionArchivePaths valid{"session-1", {first.string()}};
    const std::vector<fs::path> unsafe_paths{
        outside,
        other_plane,
        first,
        folder / ".." / "plane-b" / "session-2.json.zst",
    };
    for (const auto& path : unsafe_paths) {
      expect_refused("plane-a", {valid, {"session-2", {path.string()}}},
                     "unsafe path must be refused: " + path.string());
      Expect(fs::exists(first) && fs::exists(second),
             "all paths must be checked before the first removal");
    }
    for (const std::string name :
         {"", ".", "..", "../plane-b/session-2", "folder/session-2"}) {
      expect_refused("plane-a", {valid, {name, {}}}, "unsafe session ID: " + name);
      expect_refused(name, {valid}, "unsafe plane name: " + name);
      Expect(fs::exists(first), "an unsafe name must not remove a file");
    }

    fs::remove(second);
    fs::create_symlink(outside, second);
    expect_refused("plane-a", {valid, {"session-2", {}}},
                   "a symbolic link must be refused");
    Expect(fs::exists(first) && fs::is_symlink(second),
           "a symbolic link must stop the removal");
    fs::remove(second);
    fs::create_directories(second / "content");
    expect_refused("plane-a", {valid, {"session-2", {}}}, "a folder must be refused");
    Expect(fs::exists(first) && fs::exists(second / "content"),
           "a folder must stop the removal");

    fs::remove_all(folder);
    fs::create_directory_symlink(outside.parent_path(), folder);
    expect_refused("plane-a", {{"session-2", {}}},
                   "a symbolic link to the plane folder must be refused");

    fs::remove(folder);
    reset();
    // session-1 has no recorded path, as after an interrupted archive sweep.
    // session-2 has two equal paths. session-3 has no file.
    const std::vector<naim::InteractionSessionArchivePaths> sessions{
        {"session-1", {}},
        {"session-2", {second.string(), (folder / "." / second.filename()).string()}},
        {"session-3", {(folder / "session-3.json.zst").string()}},
    };
    Expect(service.RemoveArchiveFiles(db_path, "plane-a", sessions) == 2,
           "the result must contain the number of removed files");
    Expect(!fs::exists(first) && !fs::exists(second),
           "the archive files must be removed");
    Expect(fs::exists(outside) && fs::exists(other_plane),
           "other files must not change");
    Expect(service.RemoveArchiveFiles(db_path, "plane-a", sessions) == 0,
           "a second removal must accept absent files");
    Expect(service.RemoveArchiveFiles(db_path, "plane-c", {{"session-1", {}}}) == 0,
           "an absent archive folder must be accepted");
    std::cout << "ok: interaction-archive-removal-checks-paths" << '\n';
    fs::remove_all(root);
  } catch (...) {
    fs::remove_all(root);
    throw;
  }
}

}  // namespace

int interaction_conversation_archive_service_tests() {
  TestArchivesInactiveSessions();
  TestEachDatabaseHasItsSweep();
  TestRestoresArchivedSession();
  TestArchiveSweepContinuesAfterFailures();
  TestArchiveSweepRotatesPastOldFailures();
  TestConversationSearchRespectsOwner();
  TestExternalSubjectBindingIsScoped();
  TestRemovesOnlyConversationsOfOneOwnerInOnePlane();
  TestRemovesOnlySafeArchiveFiles();
  return 0;
}

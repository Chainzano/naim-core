#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

#include <sqlite3.h>
#include <zstd.h>

#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "interaction/interaction_conversation_archive_service.h"
#include "interaction/interaction_conversation_service.h"
#include "interaction/interaction_conversation_payload_builder.h"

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

void InsertPlane(const std::string& db_path, const std::string& plane_name) {
  sqlite3* db = nullptr;
  if (sqlite3_open(db_path.c_str(), &db) != SQLITE_OK) {
    throw std::runtime_error("failed to open sqlite db for plane insert");
  }
  const std::string sql =
      "INSERT INTO planes(name, shared_disk_name, state) VALUES('" + plane_name +
      "', '" + plane_name + "-shared', 'running');";
  char* error_message = nullptr;
  const int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &error_message);
  const std::string error =
      error_message != nullptr ? std::string(error_message) : std::string{};
  sqlite3_free(error_message);
  sqlite3_close(db);
  if (rc != SQLITE_OK) {
    throw std::runtime_error("failed to insert plane: " + error);
  }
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
    const auto user = store.CreateBootstrapAdmin("archive-user", "hash");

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

void TestRestoresArchivedSession() {
  const auto root = MakeTempRoot("interaction-restore");
  std::filesystem::create_directories(root);
  const auto cleanup = [&]() { std::filesystem::remove_all(root); };
  try {
    const std::string db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    InsertPlane(db_path, "plane-b");
    const auto user = store.CreateBootstrapAdmin("restore-user", "hash");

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
    archived_session.version = 1;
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
    const auto error =
        archive_service.RestoreArchivedSession(
            store, "plane-b", "session-2", "user", user.id);
    Expect(!error.has_value(), "restore should succeed for valid archive");

    const auto restored = store.LoadInteractionSessionForOwner(
        "plane-b", "session-2", "user", user.id);
    Expect(restored.has_value(), "restore should recreate active session");
    Expect(restored->state == "active", "restored session should be active");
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

}  // namespace

int interaction_conversation_archive_service_tests() {
  TestArchivesInactiveSessions();
  TestRestoresArchivedSession();
  TestConversationSearchRespectsOwner();
  TestExternalSubjectBindingIsScoped();
  return 0;
}

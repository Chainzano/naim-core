#include "naim/control/interaction/interaction_conversation_service.h"
#include "naim/control/interaction/provided_context_policy.h"

#include <chrono>
#include <filesystem>
#include <sqlite3.h>
#include <stdexcept>

namespace {
using namespace naim::controller;
using nlohmann::json;
void Expect(bool condition, const char *message) {
  if (!condition)
    throw std::runtime_error(message);
}
InteractionRequestContext Request(json store = true) {
  InteractionRequestContext context;
  context.payload = {{"store", store}};
  context.client_messages =
      json::array({{{"role", "user"}, {"content", "hello"}}});
  return context;
}
} // namespace

int interaction_conversation_service_tests() {
  const InteractionConversationService service;
  PlaneInteractionResolution resolution;
  resolution.status_payload = {{"plane_name", "storage-test"}};
  InteractionConversationPrincipal principal;
  principal.owner_kind = "service_account:storage-test";
  principal.auth_session_kind = "service";
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-conversation-policy-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  try {
    // A directory is not a valid database. Stateless requests must never open
    // it.
    auto provided = Request(false);
    provided.payload["messages"] = provided.client_messages;
    provided.payload["context_mode"] = "provided_only";
    provided.payload["web_lookup_disabled"] = true;
    const auto supplied = provided.payload;
    Expect(!service.PrepareRequest(root.string(), resolution, principal,
                                   &provided),
           "provided context must not open the conversation database");
    Expect(!provided.persist_conversation &&
               provided.conversation_session_id.empty() &&
               provided.payload == supplied &&
               provided.delta_messages == provided.client_messages &&
               provided.owner_kind == principal.owner_kind,
           "provided context must retain exact payload without backend session "
           "references");
    InteractionSessionResult provided_result;
    provided_result.content = "supplied answer";
    Expect(!service.PersistResponse(root.string(), resolution, &provided,
                                    provided_result),
           "provided result must not open the conversation database");
    provided.requested_session_id = "foreign-session";
    const auto provided_conflict =
        service.PrepareRequest(root.string(), resolution, principal, &provided);
    Expect(provided_conflict &&
               provided_conflict->code == "store_session_conflict",
           "provided context must reject an out-of-band saved session");
    auto ephemeral = Request(false);
    Expect(!service.PrepareRequest(root.string(), resolution, principal,
                                   &ephemeral),
           "stateless preparation must not open the conversation database");
    Expect(!ephemeral.persist_conversation &&
               !ephemeral.payload.contains("store") &&
               !ephemeral.conversation_session_id.empty() &&
               ephemeral.payload.at("messages") == ephemeral.client_messages,
           "stateless request must retain its prompt and runtime correlation");
    auto keyed = Request(false);
    keyed.payload["conversation_key"] = "maglev:Conv-1.a_b";
    Expect(!service.PrepareRequest(root.string(), resolution, principal, &keyed) &&
               keyed.conversation_key == "maglev:Conv-1.a_b" &&
               !keyed.payload.contains("conversation_key"),
           "a stateless request keeps its conversation key out of the runtime payload");
    auto provided_keyed = Request(false);
    provided_keyed.payload["messages"] = provided_keyed.client_messages;
    provided_keyed.payload["context_mode"] = "provided_only";
    provided_keyed.payload["web_lookup_disabled"] = true;
    provided_keyed.payload["conversation_key"] = "conv-p";
    ProvidedContextPolicy{}.Validate(provided_keyed.payload);
    Expect(!service.PrepareRequest(root.string(), resolution, principal,
                                   &provided_keyed) &&
               provided_keyed.conversation_key == "conv-p" &&
               !provided_keyed.payload.contains("conversation_key"),
           "a provided-only request can name its conversation");
    for (const json &value : {json(""), json(1), json("a b"), json("ключ"),
                             json(std::string(129, 'a'))}) {
      auto invalid = Request(false);
      invalid.payload["conversation_key"] = value;
      const auto error = service.PrepareRequest(root.string(), resolution,
                                                principal, &invalid);
      Expect(error && error->code == "conversation_key_invalid",
             "conversation_key is a short ASCII key");
    }
    InteractionSessionResult result;
    result.segments.emplace_back();
    result.content = "answer";
    Expect(
        !service.PersistResponse(root.string(), resolution, &ephemeral, result),
        "stateless response must not open the conversation database");
    for (const json &value : {json(nullptr), json("false"), json(0)}) {
      auto invalid = Request(value);
      const auto error = service.PrepareRequest(root.string(), resolution,
                                                principal, &invalid);
      Expect(error && error->code == "store_invalid",
             "store must be a boolean");
    }
    ephemeral = Request(false);
    ephemeral.requested_session_id = "saved-session";
    const auto conflict = service.PrepareRequest(root.string(), resolution,
                                                 principal, &ephemeral);
    Expect(conflict && conflict->code == "store_session_conflict",
           "stateless requests cannot read or update saved sessions");

    const auto db_path = (root / "controller.sqlite").string();
    naim::ControllerStore store(db_path);
    store.Initialize();
    sqlite3 *db = nullptr;
    Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK,
           "open fixture database");
    const int rc =
        sqlite3_exec(db,
                     "INSERT INTO planes(name, shared_disk_name, state) "
                     "VALUES('storage-test', 'disk', 'running');",
                     nullptr, nullptr, nullptr);
    sqlite3_close(db);
    Expect(rc == SQLITE_OK, "insert fixture plane");
    auto saved = Request();
    saved.payload.erase("store");
    Expect(!service.PrepareRequest(db_path, resolution, principal, &saved) &&
               saved.persist_conversation,
           "omitted store must preserve conversation persistence");
    Expect(!service.PersistResponse(db_path, resolution, &saved, result),
           "save normal response");
    Expect(
        store.LoadInteractionMessages(saved.conversation_session_id).size() ==
            2,
        "normal conversation keeps both messages");
    auto continued = Request(true);
    continued.requested_session_id = saved.conversation_session_id;
    continued.client_messages =
        json::array({{{"role", "user"}, {"content", "next"}}});
    Expect(
        !service.PrepareRequest(db_path, resolution, principal, &continued) &&
            continued.payload.at("messages").size() == 3,
        "saved conversation remains resumable");
    const auto read_session = [&] {
      return store.LoadInteractionSessionForOwner(
          "storage-test", saved.conversation_session_id, principal.owner_kind,
          principal.owner_user_id);
    };
    const auto previous_version = read_session().value().version;
    Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "open failure fixture");
    const auto trigger = sqlite3_exec(
        db, "CREATE TRIGGER reject_message BEFORE INSERT ON interaction_messages "
            "BEGIN SELECT RAISE(ABORT, 'message write failed'); END;",
        nullptr, nullptr, nullptr);
    sqlite3_close(db);
    Expect(trigger == SQLITE_OK, "install message failure fixture");
    bool failed = false;
    try {
      failed = service.PersistResponse(db_path, resolution, &continued, result).has_value();
    } catch (const std::exception&) {
      failed = true;
    }
    Expect(failed && read_session().value().version == previous_version &&
               store.LoadInteractionMessages(saved.conversation_session_id).size() == 2,
           "a failed response must preserve the previous version and messages");
    Expect(sqlite3_open(db_path.c_str(), &db) == SQLITE_OK, "open retry fixture");
    const auto dropped = sqlite3_exec(db, "DROP TRIGGER reject_message;",
                                      nullptr, nullptr, nullptr);
    sqlite3_close(db);
    Expect(dropped == SQLITE_OK &&
               !service.PersistResponse(db_path, resolution, &continued, result) &&
               read_session().value().version == previous_version + 1 &&
               store.LoadInteractionMessages(saved.conversation_session_id).size() == 4,
           "retry must add the new turn exactly once");
    ephemeral = Request(false);
    Expect(
        !service.PrepareRequest(db_path, resolution, principal, &ephemeral) &&
            !service.PersistResponse(db_path, resolution, &ephemeral, result),
        "stateless execution succeeds beside saved conversations");
    Expect(!store.LoadInteractionSessionForOwner(
               "storage-test", ephemeral.conversation_session_id,
               principal.owner_kind, std::nullopt),
           "stateless response leaves no stored session");
    std::filesystem::remove_all(root);
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  return 0;
}

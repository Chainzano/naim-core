#include "naim/control/infra/service_outcome_code.h"
#include "naim/control/training/training_credentials.h"
#include "naim/control/training/training_storage_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

#include <chrono>

int training_storage_tests() {
  using Json = nlohmann::json;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-storage-api-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto db = (root / "controller.sqlite").string();
  const auto check = [](bool passed, const char *message) {
    if (!passed)
      throw std::runtime_error(message);
  };
  try {
    naim::ControllerStore store(db);
    store.Initialize();
    naim::RegisteredHostRecord host;
    host.node_name = "store01";
    host.registration_state = "registered";
    host.session_state = "connected";
    host.storage_role_enabled = true;
    host.capabilities_json =
        R"({"runtime_capabilities":{"training_storage_browser":1}})";
    store.UpsertRegisteredHost(host);
    const auto admin = store.CreateBootstrapAdmin("admin");
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex("storage-tests-admin");
    session.user_id = admin.id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store.InsertAuthSession(session);
    naim::controller::AuthCredentials caller;
    caller.session_cookie_token = "storage-tests-admin";
    const naim::controller::TrainingStorageService storage(db);
    struct Reply {
      int status_code;
      std::string body;
    };
    const auto call = [&](const std::string &method, const std::string &suffix,
                          const Json &body = Json::object()) {
      const auto result = method == "POST" ? storage.Browse(caller, body)
                                           : storage.Listing(caller, suffix.substr(1));
      return Reply{naim::controller::ServiceOutcomeCode::Of(result.outcome),
                   result.payload.dump()};
    };
    check(storage.Browse({}, {{"node_name", "store01"}}).outcome ==
              naim::controller::ServiceOutcome::Unauthorized,
          "a storage listing started without an identity");
    const auto queued =
        call("POST", "",
             {{"node_name", "store01"}, {"relative_path", "training/data"}});
    check(queued.status_code == 202, "storage listing was not queued");
    const auto id = Json::parse(queued.body).at("assignment_id").get<int>();
    const auto assignment = store.LoadHostAssignment(id);
    check(assignment &&
              assignment->assignment_type == "training-storage-list" &&
              assignment->node_name == "store01",
          "storage listing changed worker ownership");
    check(call("GET", "/" + std::to_string(id)).status_code == 200,
          "queued storage listing was not readable");
    const auto claimed = store.ClaimNextHostAssignment("store01");
    check(claimed && claimed->id == id, "the storage worker could not claim its listing");
    check(store.UpdateHostAssignmentProgress(
        id, Json{{"report",
                  {{"listing",
                    {{"entries", Json::array()},
                     {"path", "/storage/training/data"}}}}}}
                .dump()), "the claimed storage listing rejected its progress");
    check(Json::parse(call("GET", "/" + std::to_string(id)).body)
                  .at("listing")
                  .at("path") == "/storage/training/data",
          "storage listing result was not returned");
    for (const auto &relative : {"../outside", "/etc", ".private"})
      check(call("POST", "",
                 {{"node_name", "store01"}, {"relative_path", relative}})
                    .status_code == 422,
            "storage API accepted an invalid path");
    check(call("POST", "", {{"node_name", "missing"}}).status_code == 422,
          "storage API accepted an unavailable node");
    const auto key = naim::GenerateSigningKeypair();
    host.public_key_base64 = key.public_key_base64;
    host.capabilities_json =
        R"({"runtime_capabilities":{"training_credentials":1,"training_storage_browser":1}})";
    store.UpsertRegisteredHost(host);
    const Json profile = {
        {"id", "private-data"},
        {"label", "Private training data"},
        {"kind", "huggingface"},
        {"node_name", "store01"},
        {"source_scope", "fixture/"},
        {"credentials", {{"token", "private-fixture-canary"}}}};
    const auto visible =
        naim::controller::SaveTrainingCredentialProfile(store, profile, {});
    check(!visible.contains("sealed_profile") &&
              visible.dump().find("private-fixture-canary") ==
                  std::string::npos,
          "saving a source profile returned its secret");
    check(store.LoadControllerSetting("training.credentials.v1")
                  ->find("private-fixture-canary") == std::string::npos,
          "the source profile was stored without node-key encryption");
    const Json operation = {{"category", "source"},
                            {"source_credentials", "node-sealed-file-v1"}};
    const Json parameters = {{"credential_profile", "private-data"},
                             {"source_type", "huggingface"},
                             {"source", "fixture/data"}};
    const auto envelope = naim::controller::ResolveTrainingCredential(
        store, "store01", operation, parameters);
    const auto opened = Json::parse(naim::OpenSealedWithSigningPrivateKeyBase64(
        envelope.get<std::string>(), key.private_key_base64));
    check(opened.at("credentials").at("token") == "private-fixture-canary",
          "the selected node could not open its source profile");
    for (const auto &source : {"other/data", "fixture/../other"}) {
      auto changed = parameters;
      changed["source"] = source;
      bool rejected = false;
      try {
        naim::controller::ResolveTrainingCredential(store, "store01",
                                                    operation, changed);
      } catch (const std::exception &) {
        rejected = true;
      }
      check(rejected, "source credentials left their allowed repository scope");
    }
    host.session_state = "disconnected";
    store.UpsertRegisteredHost(host);
    check(call("POST", "", {{"node_name", "store01"}}).status_code == 409,
          "storage API queued work on an offline node");
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  return 0;
}

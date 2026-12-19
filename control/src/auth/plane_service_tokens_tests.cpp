#include "naim/control/auth/plane_service_tokens.h"

#include <chrono>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include "naim/state/sqlite_store.h"

namespace {

using naim::controller::AuditActor;
using naim::controller::PlaneServiceTokens;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

constexpr auto* kNoAudit =
    "CREATE TRIGGER no_audit BEFORE INSERT ON auth_audit_events "
    "BEGIN SELECT RAISE(ABORT, 'no audit'); END;";

// The store closes its files before this folder is deleted.
class Folder final {
 public:
  Folder()
      : path(std::filesystem::temp_directory_path() /
             ("naim-plane-service-tokens-" +
              std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
    std::filesystem::create_directory(path);
  }
  ~Folder() {
    std::error_code error;
    std::filesystem::remove_all(path, error);
  }

  const std::filesystem::path path;
};

class Fixture final {
 public:
  Fixture() : path_(folder_.path / "controller.sqlite"), store(path_.string()), tokens(store) {
    store.Initialize();
    // These names differ in one character or continue "my_plane".
    for (const auto* plane : {"my_plane", "my-plane", "my_plane-b"}) {
      CreatePlane(plane);
      Expect(tokens.Save(plane, "sampleapp", std::string("secret-of-") + plane,
                         AuditActor::LocalCommand()),
             "the token is saved");
    }
    tokens.Save("my_plane", "search", "second-secret", AuditActor::LocalCommand());
    store.LoadOrCreatePlaneRuntimeToken("my_plane");
  }

  void CreatePlane(const std::string& name) {
    naim::DesiredState state;
    state.plane_name = name;
    state.plane_mode = naim::PlaneMode::Compute;
    state.control_root = "/tmp/" + name;
    store.ReplaceDesiredState(state, 1);
  }

  std::vector<naim::AuthAuditEventRecord> Revoked() const {
    auto events = store.LoadAuthAuditEvents();
    std::erase_if(events, [](const auto& event) {
      return event.event_type != "plane_service_token.revoke";
    });
    return events;
  }

  template <typename Change>
  static bool Fails(const Change& change) {
    try {
      change();
    } catch (const std::exception&) {
      return true;
    }
    return false;
  }

  void Sql(const std::string& text) const {
    sqlite3* db = nullptr;
    Expect(sqlite3_open(path_.string().c_str(), &db) == SQLITE_OK &&
               sqlite3_exec(db, text.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK,
           "cannot change the test database");
    sqlite3_close(db);
  }

 private:
  const Folder folder_;
  const std::filesystem::path path_;

 public:
  naim::ControllerStore store;
  PlaneServiceTokens tokens;
};

void TestPlaneDeletionRemovesItsTokens() {
  Fixture fixture;
  fixture.store.DeletePlane("my_plane");
  const auto revoked = fixture.Revoked();
  Expect(revoked.size() == 2, "each deleted token has an audit record");
  for (const auto& event : revoked) {
    Expect(event.outcome == "success" && event.actor_user_id == 0 &&
               event.remote_addr == "plane-deletion" &&
               nlohmann::json::parse(event.detail_json).at("plane") == "my_plane" &&
               event.detail_json.find("secret") == std::string::npos,
           "the audit record names the plane and has no token");
  }
  Expect(fixture.tokens.Load("my-plane", "sampleapp") == "secret-of-my-plane" &&
             fixture.tokens.Load("my_plane-b", "sampleapp") == "secret-of-my_plane-b",
         "another plane lost its token");

  fixture.CreatePlane("my_plane");
  Expect(!fixture.tokens.Load("my_plane", "sampleapp") && !fixture.tokens.Load("my_plane", "search") &&
             !fixture.store.LoadPlaneRuntimeToken("my_plane"),
         "a later plane with the same name has a token of the deleted plane");
  fixture.store.DeletePlane("my_plane");
  Expect(fixture.Revoked().size() == 2, "a plane without a token has no audit record");
}

void TestNoTokenWithoutPlane() {
  Fixture fixture;
  Expect(!fixture.tokens.Save("absent", "sampleapp", "secret", AuditActor::LocalCommand()) &&
             !fixture.tokens.Load("absent", "sampleapp") &&
             fixture.store.LoadAuthAuditEvents().size() == 4,
         "a token is saved for a plane that does not exist");

  // Tokens that stayed after the deletion of their plane.
  fixture.store.UpsertControllerSetting(
      naim::ControllerStore::PlaneServiceTokenPrefix("later") + "sampleapp", "old-secret");
  const auto old_token = fixture.store.LoadOrCreatePlaneRuntimeToken("later");
  fixture.Sql(kNoAudit);
  Expect(fixture.Fails([&]() { fixture.CreatePlane("later"); }) &&
             !fixture.store.LoadPlane("later") &&
             fixture.store.LoadPlaneRuntimeToken("later") == old_token,
         "without the audit record no plane is created");
  fixture.Sql("DROP TRIGGER no_audit;");
  fixture.CreatePlane("later");
  Expect(!fixture.tokens.Load("later", "sampleapp") &&
             !fixture.store.LoadPlaneRuntimeToken("later") && fixture.Revoked().size() == 1 &&
             fixture.Revoked().front().remote_addr == "plane-creation",
         "a new plane has the tokens of a deleted plane");
  fixture.tokens.Save("later", "sampleapp", "new-secret", AuditActor::LocalCommand());
  const auto new_token = fixture.store.LoadOrCreatePlaneRuntimeToken("later");
  fixture.CreatePlane("later");
  Expect(fixture.tokens.Load("later", "sampleapp") == "new-secret" &&
             fixture.store.LoadPlaneRuntimeToken("later") == new_token,
         "a change of a plane deleted its tokens");
}

void TestDeletionIsOneTransaction() {
  Fixture fixture;
  fixture.Sql(kNoAudit);
  Expect(fixture.Fails([&]() { fixture.store.DeletePlane("my_plane"); }) &&
             fixture.store.LoadPlane("my_plane") &&
             fixture.tokens.Load("my_plane", "sampleapp") == "secret-of-my_plane" &&
             fixture.store.LoadPlaneRuntimeToken("my_plane"),
         "without the audit record the plane and its tokens stay");
  fixture.Sql("DROP TRIGGER no_audit;");
  fixture.store.DeletePlane("my_plane");
  Expect(!fixture.store.LoadPlane("my_plane"), "the plane is deleted later");
}

}  // namespace

int plane_service_tokens_tests() {
  TestPlaneDeletionRemovesItsTokens();
  TestNoTokenWithoutPlane();
  TestDeletionIsOneTransaction();
  return 0;
}

#include "naim/control/training/training_access.h"

#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include "default_settings.h"
#include "naim/control/training/training_credential_service.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::controller::AuthCredentials Session(const std::string& name) {
  naim::controller::AuthCredentials credentials;
  credentials.method = "GET";
  credentials.path = "/api/v1/training/credentials";
  credentials.session_cookie_token = "training-access-" + name;
  return credentials;
}

}  // namespace

int training_access_tests() {
  namespace fs = std::filesystem;
  using naim::controller::ServiceOutcome;
  using naim::controller::TrainingAccess;
  const fs::path root =
      fs::temp_directory_path() /
      ("naim-training-access-" +
       naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12));
  fs::create_directories(root);
  const auto db_path = (root / "controller.sqlite").string();
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto admin = store.CreateBootstrapAdmin("admin");
    store.CreateRegistrationInvite(admin.id, "invite-operator", "2099-01-01 00:00:00");
    const auto training = store.CreateInvitedUser("invite-operator", "operator");
    store.SetTrainingOperator(training.id, true);
    store.CreateRegistrationInvite(admin.id, "invite-viewer", "2099-01-01 00:00:00");
    const auto viewer = store.CreateInvitedUser("invite-viewer", "viewer");
    for (const auto& [id, name] : {std::pair{admin.id, std::string("admin")},
                                   std::pair{training.id, std::string("operator")},
                                   std::pair{viewer.id, std::string("viewer")}}) {
      naim::AuthSessionRecord session;
      session.token_hash = naim::ComputeSha256Hex("training-access-" + name);
      session.user_id = id;
      session.session_kind = "web";
      session.expires_at = "2099-01-01 00:00:00";
      store.InsertAuthSession(session);
    }
    const auto outcome = [&](const naim::controller::AuthCredentials& caller,
                             TrainingAccess::Need need) {
      const auto denied = TrainingAccess::Check(store, caller, need);
      return denied ? denied->outcome : ServiceOutcome::Ok;
    };
    const naim::controller::AuthCredentials nobody;
    Expect(outcome(nobody, TrainingAccess::Need::Read) == ServiceOutcome::Unauthorized,
           "a caller without an identity could read");
    Expect(outcome(Session("viewer"), TrainingAccess::Need::Read) == ServiceOutcome::Ok,
           "a signed-in user could not read");
    Expect(outcome(Session("viewer"), TrainingAccess::Need::TrainingChange) ==
               ServiceOutcome::Forbidden,
           "a user without the Training role could change Training");
    Expect(outcome(Session("operator"), TrainingAccess::Need::TrainingChange) ==
               ServiceOutcome::Ok,
           "a Training operator could not change Training");
    Expect(outcome(Session("operator"), TrainingAccess::Need::AdministratorChange) ==
               ServiceOutcome::Forbidden,
           "a Training operator could make an administrator change");
    Expect(outcome(Session("admin"), TrainingAccess::Need::AdministratorChange) ==
               ServiceOutcome::Ok,
           "an administrator could not make an administrator change");
  }
  const naim::controller::TrainingCredentialService credentials(
      db_path, naim::test::kDefaultSettings.control.hugging_face);
  Expect(credentials.List({}).outcome == ServiceOutcome::Unauthorized,
         "an internal caller listed credentials without an identity");
  Expect(credentials.List(Session("viewer")).outcome == ServiceOutcome::Forbidden,
         "a user without the Training role listed credential profiles");
  Expect(credentials.List(Session("operator")).outcome == ServiceOutcome::Ok,
         "a Training operator could not list credential profiles");
  Expect(credentials.Save(Session("operator"), "huggingface", {{"id", "huggingface"}}).outcome ==
             ServiceOutcome::Forbidden,
         "a Training operator saved a credential profile");
  std::error_code ignored;
  fs::remove_all(root, ignored);
  std::cout << "training access: checks passed\n";
  return 0;
}

#include "naim/control/delegation/executor_profiles.h"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>

#include "naim/control/delegation/executor_profile.h"
#include "naim/control/delegation/task_delegation.h"
#include "naim/state/sqlite_store.h"

namespace {

using naim::controller::ExecutorProfile;
using naim::controller::ExecutorProfiles;
using naim::controller::ServiceOutcome;
using nlohmann::json;

constexpr int kUser = 7;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class Fixture final {
 public:
  Fixture()
      : folder_(std::filesystem::temp_directory_path() /
                ("naim-executor-profiles-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))),
        database((folder_ / "controller.sqlite").string()),
        profiles(database) {
    std::filesystem::create_directory(folder_);
    naim::ControllerStore(database).Initialize();
  }
  ~Fixture() {
    std::error_code error;
    std::filesystem::remove_all(folder_, error);
  }

 private:
  const std::filesystem::path folder_;

 public:
  const std::string database;
  const ExecutorProfiles profiles;
};

json Profile() {
  return {{"operation", "llm.answer"},
          {"runtime", "local-model"},
          {"backend", "cpu"},
          {"platform", "linux/amd64"},
          {"slots", 1},
          {"memory_bytes", 4096},
          {"allowed_user_ids", json::array({kUser})},
          {"endpoint", "http://127.0.0.1:8080"},
          {"path", "/v1/answer"},
          {"input_schema",
           {{"type", "object"},
            {"additionalProperties", false},
            {"properties", {{"text", {{"type", "string"}, {"maxLength", 10}}}}}}},
          {"input_bindings", {{"text", "/prompt"}}},
          {"request_template", {{"model", "fixed"}}}};
}

json With(const std::string& field, const json& value) {
  auto profile = Profile();
  profile[field] = value;
  return profile;
}

std::string ErrorCode(const json& profile) {
  try {
    (void)ExecutorProfile::Checked(profile);
  } catch (const naim::controller::TaskDelegationError& error) {
    return error.code();
  }
  return "";
}

void TestAProfileStaysLocalAndBounded() {
  Expect(ExecutorProfile::Checked(Profile()) == Profile(), "a valid profile is refused");
  const json wrong = {With("operation", "unknown.answer"),
                      With("allowed_user_ids", json::array()),
                      With("allowed_user_ids", json::array({0})),
                      With("slots", 33),
                      With("backend", "other"),
                      With("endpoint", "http://192.0.2.1:8080"),
                      With("path", "/v1/../admin"),
                      With("path", "/api/v1/planes"),
                      With("driver", "shell"),
                      With("input_bindings", {{"unknown", "/prompt"}})};
  for (const auto& profile : wrong) {
    Expect(ErrorCode(profile) == "invalid_profile", "accepted: " + profile.dump());
  }
}

void TestTheTaskSetsOnlyBoundFields() {
  const auto request =
      ExecutorProfile::BuildRequest(Profile(), {{"input", {{"text", "hello"}}}});
  Expect(request == json{{"model", "fixed"}, {"prompt", "hello"}}, "wrong request");
  for (const json& input : {json{{"model", "other"}}, json{{"text", "longer than ten"}}}) {
    bool refused = false;
    try {
      (void)ExecutorProfile::BuildRequest(Profile(), {{"input", input}});
    } catch (const std::exception&) {
      refused = true;
    }
    Expect(refused, "accepted the input " + input.dump());
  }
}

void TestReplaceChecksAllProfiles() {
  const Fixture fixture;
  const auto replace = [&](const json& profiles) {
    return fixture.profiles.Replace(profiles.dump());
  };
  const auto refused = [&](const json& profiles, const std::string& error) {
    const auto result = replace(profiles);
    Expect(result.outcome == ServiceOutcome::Unprocessable &&
               result.payload == json{{"error", error}},
           "wrong refusal: " + result.payload.dump());
  };
  Expect(replace(json::array({Profile()})).payload == json{{"updated", true}}, "not saved");
  refused(json::object(), "bounded_executor_list_required");
  refused(json::array({Profile(), Profile()}), "duplicate_executor_profile");
  auto larger = With("operation", "llm.summary");
  larger["slots"] = 2;
  refused(json::array({Profile(), larger}), "shared_runtime_limits_must_match");
  Expect(fixture.profiles.Load() == json::array({Profile()}), "a refusal changed the profiles");
}

void TestAWrongStoredProfileIsLeftOut() {
  const Fixture fixture;
  naim::ControllerStore(fixture.database)
      .UpsertControllerSetting("delegation.executor-profiles",
                               json::array({With("slots", 33), Profile()}).dump());
  auto left_out = json::array();
  Expect(fixture.profiles.Load(&left_out) == json::array({Profile()}) && left_out.size() == 1 &&
             left_out.at(0).at("index") == 0,
         "one wrong profile stops the others");
}

void TestOnlyAnAllowedUserAndAnEqualProfile() {
  const Fixture fixture;
  auto restricted = Profile();
  restricted["runtime"] = "other-model";
  restricted["allowed_user_ids"] = json::array({kUser + 1});
  fixture.profiles.Replace(json::array({Profile(), restricted}).dump());
  const json task = {{"operation", "llm.answer"}, {"input", {{"text", "hello"}}}};
  Expect(fixture.profiles.Permits(kUser, task) && fixture.profiles.Permits(kUser + 1, task) &&
             !fixture.profiles.Permits(kUser + 2, task),
         "task admission must require a profile for the user and operation");

  json capability = {{"runtime", "local-model"},
                     {"operation", "llm.answer"},
                     {"profile_digest", ExecutorProfile::Digest(Profile())}};
  Expect(fixture.profiles.Find(capability) == Profile(), "the profile is not found");
  const json other_capability = {{"runtime", "other-model"},
                                 {"operation", "llm.answer"},
                                 {"profile_digest", ExecutorProfile::Digest(restricted)}};
  Expect(fixture.profiles.PermitsCapability(kUser, capability) &&
             !fixture.profiles.PermitsCapability(kUser, other_capability) &&
             fixture.profiles.PermitsCapability(kUser + 1, other_capability) &&
             !fixture.profiles.PermitsCapability(kUser + 1, capability),
         "each capability must use its selected profile's users");
  fixture.profiles.Replace(json::array({With("path", "/v1/other")}).dump());
  bool revoked = false;
  try {
    (void)fixture.profiles.Find(capability);
  } catch (const naim::controller::TaskDelegationError& error) {
    revoked = error.code() == "executor_revoked";
  }
  Expect(revoked, "a changed profile still runs the task");
  Expect(!fixture.profiles.PermitsCapability(kUser, capability),
         "a revoked capability cannot authorize the user");
}

}  // namespace

int executor_profiles_tests() {
  TestAProfileStaysLocalAndBounded();
  TestTheTaskSetsOnlyBoundFields();
  TestReplaceChecksAllProfiles();
  TestAWrongStoredProfileIsLeftOut();
  TestOnlyAnAllowedUserAndAnEqualProfile();
  std::cout << "ok: executor profiles\n";
  return 0;
}

#include "naim/api/training/training_budget_http_service.h"
#include "default_settings.h"
#include "naim/control/training/training_budget.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

#include <chrono>
#include <filesystem>
#include <stdexcept>

using naim::HttpRequest;

int training_budget_http_service_tests() {
  using Json = nlohmann::json;
  const auto root =
      std::filesystem::temp_directory_path() /
      ("naim-budget-http-check-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto path = (root / "controller.sqlite").string();
  const auto check = [](bool ok, const char *message) {
    if (!ok)
      throw std::runtime_error(message);
  };
  try {
    naim::ControllerStore store(path);
    store.Initialize();
    const auto admin =
        store.CreateBootstrapAdmin("admin");
    const auto invited = [&](const std::string &name, bool training) {
      store.CreateRegistrationInvite(admin.id, "invite-" + name,
                                     "2099-01-01 00:00:00");
      const auto user = store.CreateInvitedUser("invite-" + name, name);
      if (training)
        store.SetTrainingOperator(user.id, true);
      return user;
    };
    const auto owner = invited("operator", true);
    const auto other = invited("other", true);
    const auto viewer = invited("viewer", false);
    for (const auto &user : {admin, owner, other, viewer}) {
      naim::AuthSessionRecord session;
      session.token_hash = naim::ComputeSha256Hex("budget-web-" + user.username);
      session.user_id = user.id;
      session.session_kind = "web";
      session.expires_at = "2099-01-01 00:00:00";
      store.InsertAuthSession(session);
    }
    const naim::controller::TrainingBudgetHttpService service(naim::test::kDefaultSettings.sign_in);
    const auto request =
        [&](const std::string &method, const std::string &suffix,
            const std::string &username, Json body = Json::object(),
            const std::string &origin = "") {
          HttpRequest input;
          input.method = method;
          input.path = "/api/v1/training/budgets" + suffix;
          input.body = body.dump();
          input.headers["content-type"] = "application/json";
          input.headers["host"] = "naim.test";
          if (!username.empty())
            input.headers["cookie"] = "naim.sid=budget-web-" + username;
          if (!origin.empty())
            input.headers["origin"] = origin;
          const auto result = service.TryHandle(path, naim::controller::RoutedRequest(input));
          check(result.has_value(), "the Training budget API was not routed");
          return *result;
        };
    check(request("GET", "", "").status_code == 403,
          "an anonymous caller accessed budgets");
    check(request("GET", "", "viewer").status_code == 403,
          "an ordinary client accessed experiment budgets");
    auto response = request("POST", "", "operator",
                            {{"name", "Shared acceptance"},
                             {"limit_hours", 8},
                             {"owner_username", "admin"}});
    check(response.status_code == 201,
          "a Training operator could not create a shared budget");
    const auto created = Json::parse(response.body).at("budget");
    const std::string id = created.at("id");
    check(created.at("owner_user_id") == admin.id &&
              created.at("creator_user_id") == owner.id,
          "responsibility transfer lost the creator or budget owner");
    check(request("GET", "/" + id, "operator").status_code == 200 &&
              request("GET", "/" + id, "admin").status_code == 200,
          "the budget owner or creator lost access");
    check(
        request("GET", "/" + id, "other").status_code == 404 &&
            Json::parse(request("GET", "", "other").body).at("budgets").empty(),
        "an unrelated Training operator saw a private experiment budget");
    check(
        request("PUT", "/" + id, "other", {{"limit_hours", 100}}).status_code ==
            404,
        "an unrelated operator changed the shared allowance");
    check(request("PUT", "/" + id, "operator", {{"limit_hours", 100}},
                  "https://different.invalid")
                  .status_code == 403,
          "a cross-origin browser request increased the allowance");
    check(request("PUT", "/" + id, "operator", {{"limit_hours", 7}})
                  .status_code == 409,
          "a budget decrease replaced the approved limit");
    check(request("PUT", "/" + id, "operator", {{"limit_hours", "9"}})
                  .status_code == 422,
          "a string allowance passed numeric validation");
    check(request("PUT", "/" + id, "operator", {{"limit_hours", 9}})
                  .status_code == 200,
          "an explicit allowance increase failed");
    check(request("POST", "", "operator",
                  {{"name", "Invalid owner"},
                   {"limit_hours", 1},
                   {"owner_username", "viewer"}})
                  .status_code == 422,
          "a budget was assigned to an ordinary client");
    check(request("GET", "/" + id + "/leases", "operator").status_code == 200,
          "the owner could not inspect experiment GPU allocations");
    const auto history = request("GET", "/" + id + "/history", "operator");
    check(history.status_code == 200 &&
              Json::parse(history.body).at("changes").size() == 2 &&
              Json::parse(history.body)
                      .at("changes")
                      .front()
                      .at("actor_username") == owner.username &&
              request("GET", "/" + id + "/history", "other").status_code == 404,
          "the allowance history lost its author or owner access control");
    check(request("POST", "/" + id + "/leases", "operator",
                  {{"maximum_gpu_ms", 3600000}})
                  .status_code == 405,
          "a browser bypassed worker-bound GPU activation");
  } catch (...) {
    std::filesystem::remove_all(root);
    throw;
  }
  std::filesystem::remove_all(root);
  return 0;
}

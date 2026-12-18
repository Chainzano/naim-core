#include "naim/control/auth/auth_support_service.h"
#include "naim/control/training/training_budget.h"
#include "naim/control/training/training_request_credentials.h"
#include "naim/control/training/training_service.h"
#include "naim/http/http_message_support.h"
#include "naim/http/http_request_reader.h"

#include <algorithm>
#include <cstdlib>

namespace naim::controller {
std::optional<HttpResponse>
TrainingService::HandleBudgets(const std::string &db_path,
                               const HttpRequest &request) const {
  using Json = nlohmann::json;
  const std::string prefix = "/api/v1/training/budgets";
  if (request.path != prefix && !request.path.starts_with(prefix + "/"))
    return std::nullopt;
  try {
    ControllerStore store(db_path);
    AuthSupportService auth;
    const auto session = auth.AuthenticateControllerUserSession(store, TrainingRequestCredentials::From(request));
    if (!session || (session->first.role != "admin" &&
                     session->first.role != "training_operator"))
      return BuildJson(
          403,
          {{"message",
            "Sign in as a Training operator to manage experiment budgets."}});
    const auto &user = session->first;
    if (request.method != "GET") {
      const auto content = request.headers.find("content-type");
      if (content == request.headers.end() ||
          !content->second.starts_with("application/json"))
        return BuildJson(
            415, {{"message", "Send the budget change as application/json."}});
      const auto origin = request.headers.find("origin");
      if (origin != request.headers.end()) {
        const auto host = request.headers.find("host");
        const auto configured = std::getenv("NAIM_WEBAUTHN_ORIGIN");
        const std::string expected =
            configured && *configured ? configured
            : host == request.headers.end()
                ? ""
                : std::string(naim::controller::HttpRequestReader::IsSecureTransport(request)
                                  ? "https://"
                                  : "http://") +
                      host->second;
        if (origin->second != expected)
          return BuildJson(
              403,
              {{"message", "Open the budget settings on this NAIM address."}});
      }
    }
    TrainingBudgetLedger ledger(db_path);
    const auto body = request.method == "POST" || request.method == "PUT"
                          ? naim::controller::HttpMessageSupport::ParseJsonBody(request)
                          : Json::object();
    if (request.path == prefix) {
      if (request.method == "GET")
        return BuildJson(
            200, {{"budgets", ledger.List(user.id, user.role == "admin")}});
      if (request.method != "POST")
        return BuildJson(
            405,
            {{"message", "Use GET to list budgets or POST to create one."}});
      if (!body.at("limit_hours").is_number())
        throw std::invalid_argument("Enter a numeric GPU-hour limit.");
      int owner = user.id;
      const auto name = body.value("owner_username", std::string{});
      if (!name.empty()) {
        const auto responsible = store.LoadUserByUsername(name);
        if (!responsible || (responsible->role != "admin" &&
                             responsible->role != "training_operator"))
          throw std::invalid_argument("Choose an existing administrator or "
                                      "Training operator as the budget owner.");
        owner = responsible->id;
      }
      return BuildJson(201, {{"budget", ledger.Create(body.at("name"),
                                                      body.at("limit_hours"),
                                                      owner, user.id)}});
    }
    const auto suffix = request.path.substr(prefix.size() + 1);
    const auto separator = suffix.find('/');
    const auto id = suffix.substr(0, separator);
    if (id.size() != 32 ||
        !std::all_of(id.begin(), id.end(), [](unsigned char c) {
          return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
        }))
      return BuildJson(404, {{"message", "Training budget not found."}});
    const auto budget = ledger.Read(id);
    if (user.role != "admin" && budget.at("owner_user_id") != user.id &&
        budget.at("creator_user_id") != user.id)
      return BuildJson(404, {{"message", "Training budget not found."}});
    if (separator != std::string::npos) {
      if (suffix.substr(separator + 1) == "history" &&
          request.method == "GET") {
        auto changes = ledger.History(id);
        for (auto &change : changes) {
          const auto actor = store.LoadUserById(change.at("actor_user_id"));
          change["actor_username"] =
              actor ? actor->username
              : change.at("actor_user_id") == 0
                  ? "system"
                  : "User " +
                        std::to_string(change.at("actor_user_id").get<int>());
        }
        return BuildJson(200, {{"changes", changes}});
      }
      if (suffix.substr(separator + 1) == "leases" && request.method == "GET") {
        auto leases = ledger.Leases(id);
        for (auto &lease : leases) {
          const auto job = store.LoadModelTrainingJob(lease.at("job_id"));
          lease["job_name"] =
              job ? job->output_name : lease.at("job_id").get<std::string>();
          const auto run = store.LoadModelTrainingRun(lease.at("run_id"));
          lease["run_name"] =
              run ? Json::parse(run->payload_json).value("output_name", "")
                  : lease.at("run_id").get<std::string>();
        }
        return BuildJson(200, {{"leases", leases}});
      }
      return BuildJson(
          405,
          {{"message", "Use GET to read the experiment GPU allocations."}});
    }
    if (request.method == "GET")
      return BuildJson(200, {{"budget", budget}});
    if (request.method == "PUT") {
      if (!body.at("limit_hours").is_number())
        throw std::invalid_argument("Enter a numeric GPU-hour limit.");
      return BuildJson(
          200,
          {{"budget", ledger.Increase(id, body.at("limit_hours"), user.id)}});
    }
    return BuildJson(
        405, {{"message",
               "Use GET to read the budget or PUT to increase its limit."}});
  } catch (const TrainingBudgetConflict &error) {
    return BuildJson(409, {{"message", error.what()}});
  } catch (const Json::exception &) {
    return BuildJson(
        422,
        {{"message", "Complete the budget name and numeric GPU-hour limit."}});
  } catch (const std::out_of_range &) {
    return BuildJson(404, {{"message", "Training budget not found."}});
  } catch (const std::invalid_argument &error) {
    return BuildJson(422, {{"message", error.what()}});
  } catch (const std::exception &error) {
    return BuildJson(500, {{"message", error.what()}});
  }
}
} // namespace naim::controller

#include "naim/api/training/training_budget_http_service.h"

#include <cstdlib>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/control/infra/service_outcome_code.h"
#include "naim/control/training/training_budget_service.h"
#include "naim/http/http_message_support.h"
#include "naim/http/http_request_reader.h"

namespace naim::controller {

namespace {

constexpr char kPrefix[] = "/api/v1/training/budgets";

}  // namespace

std::optional<HttpResponse> TrainingBudgetHttpService::TryHandle(
    const std::string& db_path,
    const HttpRequest& request) const {
  const std::string prefix = kPrefix;
  if (request.path != prefix && !request.path.starts_with(prefix + "/")) {
    return std::nullopt;
  }
  const TrainingBudgetService budgets(db_path);
  const auto caller = AuthRequestCredentials::From(request);
  if (auto denied = budgets.CheckAccess(caller)) {
    return Reply(*denied);
  }
  if (request.method != "GET") {
    if (auto rejected = CheckTransport(request)) {
      return rejected;
    }
  }
  auto body = nlohmann::json::object();
  if (request.method == "POST" || request.method == "PUT") {
    body = request.body.empty() ? nlohmann::json::object()
                                : nlohmann::json::parse(request.body, nullptr, false);
    if (body.is_discarded()) {
      return Reply(TrainingBudgetService::IncompleteBody());
    }
  }
  if (request.path == prefix) {
    if (request.method == "GET") {
      return Reply(budgets.List(caller));
    }
    if (request.method != "POST") {
      return Reply(405, "Use GET to list budgets or POST to create one.");
    }
    return Reply(budgets.Create(caller, body));
  }
  const auto suffix = request.path.substr(prefix.size() + 1);
  const auto separator = suffix.find('/');
  const auto id = suffix.substr(0, separator);
  if (separator != std::string::npos) {
    const auto action = suffix.substr(separator + 1);
    if (request.method == "GET" && action == "history") {
      return Reply(budgets.History(caller, id));
    }
    if (request.method == "GET" && action == "leases") {
      return Reply(budgets.Leases(caller, id));
    }
  } else if (request.method == "GET") {
    return Reply(budgets.Read(caller, id));
  } else if (request.method == "PUT") {
    return Reply(budgets.Increase(caller, id, body));
  }
  // An unsupported method: a budget that the caller may not read stays
  // not found.
  const auto budget = budgets.Read(caller, id);
  if (budget.outcome != ServiceOutcome::Ok) {
    return Reply(budget);
  }
  return separator != std::string::npos
             ? Reply(405, "Use GET to read the experiment GPU allocations.")
             : Reply(405, "Use GET to read the budget or PUT to increase its limit.");
}

std::optional<HttpResponse> TrainingBudgetHttpService::CheckTransport(
    const HttpRequest& request) {
  const auto content = request.headers.find("content-type");
  if (content == request.headers.end() || !content->second.starts_with("application/json")) {
    return Reply(415, "Send the budget change as application/json.");
  }
  const auto origin = request.headers.find("origin");
  if (origin == request.headers.end()) {
    return std::nullopt;
  }
  const auto host = request.headers.find("host");
  const auto configured = std::getenv("NAIM_WEBAUTHN_ORIGIN");
  const std::string expected =
      configured && *configured ? configured
      : host == request.headers.end()
          ? ""
          : std::string(HttpRequestReader::IsSecureTransport(request) ? "https://" : "http://") +
                host->second;
  if (origin->second != expected) {
    return Reply(403, "Open the budget settings on this NAIM address.");
  }
  return std::nullopt;
}

HttpResponse TrainingBudgetHttpService::Reply(const ServiceResult& result) {
  return HttpMessageSupport::BuildJsonResponse(ServiceOutcomeCode::Of(result.outcome),
                                               result.payload);
}

HttpResponse TrainingBudgetHttpService::Reply(int status_code, const std::string& message) {
  return HttpMessageSupport::BuildJsonResponse(status_code, {{"message", message}});
}

}  // namespace naim::controller

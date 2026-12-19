#include "naim/api/training/training_budget_http_service.h"

#include <cstdlib>

#include <nlohmann/json.hpp>

#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/training/training_http_reply.h"
#include "naim/control/training/training_budget_service.h"
#include "naim/http/http_request_reader.h"

namespace naim::controller {

std::optional<HttpResponse> TrainingBudgetHttpService::TryHandle(
    const std::string& db_path,
    const RoutedRequest& request) const {
  using Action = ServiceResult (*)(const TrainingBudgetService& budgets,
                                   const AuthCredentials& caller,
                                   const RoutedRequest& request,
                                   const nlohmann::json& body);
  static const RouteActions<Action> actions{
      {"training.budgets.list",
       [](const TrainingBudgetService& budgets, const AuthCredentials& caller,
          const RoutedRequest&, const nlohmann::json&) {
         return budgets.List(caller);
       }},
      {"training.budget.create",
       [](const TrainingBudgetService& budgets, const AuthCredentials& caller,
          const RoutedRequest&, const nlohmann::json& body) {
         return budgets.Create(caller, body);
       }},
      {"training.budget.read",
       [](const TrainingBudgetService& budgets, const AuthCredentials& caller,
          const RoutedRequest& request, const nlohmann::json&) {
         return budgets.Read(caller, request.Argument("id"));
       }},
      {"training.budget.increase",
       [](const TrainingBudgetService& budgets, const AuthCredentials& caller,
          const RoutedRequest& request, const nlohmann::json& body) {
         return budgets.Increase(caller, request.Argument("id"), body);
       }},
      {"training.budget.history",
       [](const TrainingBudgetService& budgets, const AuthCredentials& caller,
          const RoutedRequest& request, const nlohmann::json&) {
         return budgets.History(caller, request.Argument("id"));
       }},
      {"training.budget.leases",
       [](const TrainingBudgetService& budgets, const AuthCredentials& caller,
          const RoutedRequest& request, const nlohmann::json&) {
         return budgets.Leases(caller, request.Argument("id"));
       }},
  };
  // The answer to a wrong method, for each path.
  static const RouteActions<const char*> refusals{
      {"training.budgets.list", "Use GET to list budgets or POST to create one."},
      {"training.budget.read", "Use GET to read the budget or PUT to increase its limit."},
      {"training.budget.history", "Use GET to read the experiment GPU allocations."},
      {"training.budget.leases", "Use GET to read the experiment GPU allocations."},
  };
  const auto* refusal = refusals.FindPath(request);
  if (refusal == nullptr) {
    return std::nullopt;
  }
  const HttpRequest& http = request.http();
  const TrainingBudgetService budgets(db_path);
  const auto caller = AuthRequestCredentials::From(http);
  if (auto denied = budgets.CheckAccess(caller)) {
    return TrainingHttpReply::Of(*denied);
  }
  if (http.method != "GET") {
    if (auto rejected = CheckTransport(http)) {
      return rejected;
    }
  }
  auto body = nlohmann::json::object();
  if (http.method == "POST" || http.method == "PUT") {
    body = http.body.empty() ? nlohmann::json::object()
                             : nlohmann::json::parse(http.body, nullptr, false);
    if (body.is_discarded()) {
      return TrainingHttpReply::Of(TrainingBudgetService::IncompleteBody());
    }
  }
  if (const auto* action = actions.Find(request)) {
    return TrainingHttpReply::Of((*action)(budgets, caller, request, body));
  }
  if (request.arguments().contains("id")) {
    // A budget that the caller may not read stays not found.
    const auto budget = budgets.Read(caller, request.Argument("id"));
    if (budget.outcome != ServiceOutcome::Ok) {
      return TrainingHttpReply::Of(budget);
    }
  }
  return TrainingHttpReply::Message(405, *refusal);
}

std::optional<HttpResponse> TrainingBudgetHttpService::CheckTransport(
    const HttpRequest& request) {
  const auto content = request.headers.find("content-type");
  if (content == request.headers.end() || !content->second.starts_with("application/json")) {
    return TrainingHttpReply::Message(415, "Send the budget change as application/json.");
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
    return TrainingHttpReply::Message(403, "Open the budget settings on this NAIM address.");
  }
  return std::nullopt;
}

}  // namespace naim::controller

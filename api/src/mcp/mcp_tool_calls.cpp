#include "naim/api/mcp/mcp_tool_calls.h"

#include <algorithm>
#include <cstdint>
#include <set>
#include <stdexcept>
#include <utility>

#include "naim/api/mcp/mcp_operations.h"
#include "naim/api/mcp/mcp_reply.h"
#include "naim/api/mcp/mcp_request_claim.h"
#include "naim/api/mcp/mcp_result_summary.h"
#include "naim/api/mcp/mcp_training_owner.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/training/training_budget.h"
#include "naim/knowledge/context_budget.h"
#include "naim/operations/operation_registry.h"
#include "naim/security/crypto_utils.h"

namespace naim::controller {

namespace {

constexpr std::size_t kMaxResultBytes = 64 * 1024;
constexpr std::size_t kMaxObjectBytes = 200;

}  // namespace

McpToolCalls::McpToolCalls(const std::string& database, McpDispatch dispatch)
    : store_(database), keys_(database), dispatch_(std::move(dispatch)) {
  store_.Initialize();
}

nlohmann::json McpToolCalls::Authenticate(const std::string& secret) {
  return keys_.Authenticate(secret);
}

HttpResponse McpToolCalls::Run(const Json& key, const std::string& tool, const Json& arguments,
                               const std::string& remote_address) {
  try {
    return RunTool(key, tool, arguments, remote_address);
  } catch (...) {
    return McpReply::OfCurrentException();
  }
}

HttpResponse McpToolCalls::RunTool(const Json& key, const std::string& tool,
                                   const Json& arguments, const std::string& remote_address) {
  if (tool == "naim_discover" || tool == "naim_describe") {
    return McpReply::Of(200, Discover(key, arguments, tool == "naim_describe"));
  }
  const std::string name = arguments.at("operation");
  const auto* operation = operations::OperationRegistry::Find(name);
  if (operation == nullptr || !McpOperationAllowed(key, *operation)) {
    keys_.Audit(key.at("id"), name, "", 403);
    return McpReply::Of(403, {{"code", "operation_forbidden"}});
  }
  if ((tool == "naim_apply") != operation->apply) {
    return McpReply::Of(422, {{"code", "use_read_or_apply_for_the_operation_kind"}});
  }
  const Call call{.key = key,
                  .operation = *operation,
                  .arguments = arguments.value("arguments", Json::object()),
                  .options = arguments.value("options", Json::object()),
                  .request_id = operation->apply ? arguments.at("request_id").get<std::string>()
                                                 : std::string{}};
  return RunOperation(call, remote_address);
}

nlohmann::json McpToolCalls::Discover(const Json& key, const Json& arguments,
                                      const bool description) {
  Json items = Json::array();
  const auto module = arguments.value("module", std::string{});
  const auto query = arguments.value("query", std::string{});
  const auto name = arguments.value("operation", std::string{});
  for (const auto& operation : operations::OperationRegistry::All()) {
    const bool selected = (module.empty() || operation.module == module) &&
                          (name.empty() || operation.name == name) &&
                          (query.empty() || operation.name.contains(query) ||
                           operation.description.contains(query));
    if (!selected || !McpOperationAllowed(key, operation)) {
      continue;
    }
    auto item = McpOperationDescription(operation);
    if (!description) {
      item.erase("input_schema");
    }
    items.push_back(std::move(item));
  }
  if (description && items.empty()) {
    throw std::out_of_range("The requested operation is not available to this key.");
  }
  return McpCompactResult({{"operations", items}}, arguments.value("options", Json::object()));
}

HttpResponse McpToolCalls::RunOperation(const Call& call, const std::string& remote_address) {
  const auto request = Request(call, remote_address);
  CheckObjectOwner(call);
  if (call.operation.apply && (call.request_id.empty() || call.request_id.size() > 128)) {
    throw std::invalid_argument("Use a stable request_id of 1 to 128 bytes for each change.");
  }
  if (const auto refusal = CheckTraining(call, request)) {
    return *refusal;
  }
  if (!call.operation.apply) {
    return Finish(call, Perform(call, request));
  }
  if (const auto answer = Claim(call)) {
    return *answer;
  }
  McpRequestClaim claim(keys_, call.KeyId(), call.request_id);
  const auto response = Perform(call, request);
  // The module answered: the change is done or refused. A later failure must
  // keep the claim, so that somebody looks at the state.
  if (response.status_code < 500) {
    claim.Keep();
  }
  return Finish(call, response);
}

// Cookies, identity headers and credentials of the caller never go to a
// module.
HttpRequest McpToolCalls::Request(const Call& call, const std::string& remote_address) const {
  const auto& name = call.operation.name;
  auto request = McpOperationRequest(call.operation, call.arguments);
  if (name == "training.runs" && !call.options.value("detail", false)) {
    request.query_params["view"] = "summary";
  }
  request.mcp_identity = McpRequestIdentity{call.Owner(), call.KeyId(), !call.operation.apply};
  request.remote_address = remote_address;
  if (name == "training.draft.create" || name == "training.draft.update" ||
      name == "training.plan.create") {
    auto body = Json::parse(request.body);
    body["operator_username"] = store_.LoadUserById(call.Owner())->username;
    body.erase("mcp_key_id");
    body.erase("owner_user_id");
    request.body = body.dump();
  }
  return request;
}

void McpToolCalls::CheckObjectOwner(const Call& call) {
  const auto& name = call.operation.name;
  if (McpTrainingOwner(store_, call.Owner()).Check(name, call.arguments)) {
    return;
  }
  if (!call.arguments.contains("id") || !name.starts_with("training.")) {
    return;
  }
  const std::string id = call.arguments.at("id");
  if (name.starts_with("training.budget.")) {
    const auto budget = TrainingBudgetLedger(store_.db_path()).Read(id);
    if (budget.at("owner_user_id") != call.Owner() &&
        budget.at("creator_user_id") != call.Owner()) {
      throw std::out_of_range("Training budget not found for this owner.");
    }
    return;
  }
  if (name.starts_with("training.draft.") || name == "training.validate" ||
      name == "training.start") {
    if (!keys_.OwnsDraft(id, call.Owner())) {
      throw std::out_of_range("Training draft not found for this owner.");
    }
    return;
  }
  const bool job =
      name == "training.metrics" || name == "training.logs" || name == "training.events";
  if (!(job ? OwnsJob(id, call.Owner()) : OwnsRun(id, call.Owner()))) {
    throw std::out_of_range("Training object not found for this owner.");
  }
}

bool McpToolCalls::OwnsRun(const std::string& id, const int owner) const {
  const auto record = store_.LoadModelTrainingRun(id);
  return record && RunOwner(record->payload_json) == owner;
}

bool McpToolCalls::OwnsJob(const std::string& id, const int owner) const {
  for (const auto& record : store_.LoadModelTrainingRunSummaries()) {
    if (RunOwner(record.payload_json) != owner) {
      continue;
    }
    const auto run = Json::parse(record.payload_json);
    for (const auto& stage : run.at("stages")) {
      const auto& jobs = stage.at("job_ids");
      if (std::ranges::find(jobs, Json(id)) != jobs.end()) {
        return true;
      }
    }
  }
  return false;
}

int McpToolCalls::RunOwner(const std::string& payload) {
  return Json::parse(payload).value("operator", Json::object()).value("user_id", 0);
}

std::optional<HttpResponse> McpToolCalls::CheckTraining(const Call& call,
                                                        const HttpRequest& request) {
  if (call.operation.name != "training.start" && call.operation.name != "training.validate") {
    return std::nullopt;
  }
  HttpRequest read;
  read.path = "/api/v1/training/drafts/" + call.arguments.at("id").get<std::string>();
  read.mcp_identity = request.mcp_identity;
  const auto current = dispatch_(read);
  if (current.status_code != 200) {
    return current;
  }
  const auto draft = Json::parse(current.body).at("draft");
  const auto key = keys_.Read(call.KeyId());
  const auto& usage = key.at("usage");
  const auto gpu_ms = usage.at("used_gpu_ms").get<std::int64_t>() +
                      usage.at("reserved_gpu_ms").get<std::int64_t>();
  const auto remaining = key.at("gpu_limit_hours").get<double>() - gpu_ms / 3600000.0;
  if (draft.value("gpu_budget_hours", 0.0) > remaining + 1e-9) {
    return McpReply::Of(422, {{"code", "key_gpu_allowance_exceeded"},
                              {"remaining_gpu_hours", std::max(0.0, remaining)}});
  }
  return CheckCleanupBlocks(key, draft);
}

std::optional<HttpResponse> McpToolCalls::CheckCleanupBlocks(const Json& key,
                                                             const Json& draft) const {
  const auto permission = key.value("model_delete", std::string("none"));
  for (const auto& block : draft.at("graph").at("nodes")) {
    const auto settings = block.value("settings", Json::object());
    if ((block.at("type") != "release_workspaces" && block.at("type") != "cleanup_artifacts") ||
        !settings.value("enabled", true)) {
      continue;
    }
    if (permission == "none") {
      return McpReply::Of(403, {{"code", "training_cleanup_not_permitted"}});
    }
    const auto source =
        settings.value("options", Json::object()).value("source_run", std::string{});
    if (source.empty() || permission == "all") {
      continue;
    }
    const auto record = store_.LoadModelTrainingRun(source);
    if (!record || Json::parse(record->payload_json).value("mcp_key_id", std::string{}) !=
                       key.at("id").get<std::string>()) {
      return McpReply::Of(403, {{"code", "cleanup_requires_a_run_created_by_this_key"}});
    }
  }
  return std::nullopt;
}

std::optional<HttpResponse> McpToolCalls::Claim(const Call& call) {
  const auto fingerprint = naim::ComputeSha256Hex(
      Json{{"operation", call.operation.name}, {"arguments", call.arguments}}.dump());
  const auto claim = keys_.ClaimRequest(call.KeyId(), call.request_id, fingerprint);
  if (claim.at("state") == "completed") {
    return McpReply::Of(200, claim.at("response"));
  }
  if (claim.at("state") != "claimed") {
    return McpReply::Of(409, {{"code", "request_in_progress_or_needs_reconciliation"},
                              {"message",
                               "Read the target state before retrying. Do not issue a new change "
                               "ID blindly."}});
  }
  return std::nullopt;
}

HttpResponse McpToolCalls::Perform(const Call& call, const HttpRequest& request) {
  if (call.operation.name != "models.deletion.status") {
    return dispatch_(request);
  }
  const auto& body = call.arguments.at("body");
  return McpReply::Of(200, TrainingArtifactCleanup(store_).ReadOwned(
                               body.at("plan_id"), body.at("run_id"), call.Owner(),
                               call.KeyId()));
}

HttpResponse McpToolCalls::Finish(const Call& call, const HttpResponse& response) {
  const auto& name = call.operation.name;
  auto result = Json::parse(response.body, nullptr, false);
  if (result.is_discarded()) {
    result = {{"message", "The module did not return JSON."}};
  }
  if (response.status_code < 300 && result.contains("draft") &&
      (name == "training.draft.create" || name == "training.plan.create")) {
    keys_.OwnDraft(result.at("draft").at("id"), call.KeyId(), call.Owner());
  }
  KeepOwned(call, result);
  McpResultSummary::Apply(name, call.options, result);
  auto options = call.options;
  if (response.status_code >= 400) {
    // The selected fields could hide the reason of the failure.
    options.erase("select");
  }
  auto output = McpCompactResult(result, options);
  output["status_code"] = response.status_code;
  output["operation"] = name;
  if (call.operation.apply && output.dump().size() > kMaxResultBytes) {
    output = Receipt(call, result, response.status_code);
  }
  // The list of the calls keeps 200 bytes of the name of an object.
  const auto object =
      knowledge::ContextUtf8Prefix(call.arguments.value("id", std::string{}), kMaxObjectBytes);
  keys_.Audit(call.KeyId(), name, object, response.status_code);
  if (call.operation.apply && response.status_code < 500) {
    // chat.sessions.delete must leave no copy of an answer. An error of a chat
    // can have a part of the answer.
    keys_.FinishRequest(call.KeyId(), call.request_id,
                        call.operation.module == "chat"
                            ? Receipt(call, result, response.status_code)
                            : output);
  }
  if (output.dump().size() > kMaxResultBytes) {
    return McpReply::Of(413, {{"code", "result_too_large"},
                              {"message",
                               "Select JSON pointer fields and use a smaller page. The change, if "
                               "any, is already recorded under request_id."}});
  }
  return McpReply::Of(200, output);
}

void McpToolCalls::KeepOwned(const Call& call, Json& result) {
  McpTrainingOwner(store_, call.Owner()).Filter(call.operation.name, result);
  if (call.operation.name == "training.drafts" && result.contains("drafts")) {
    auto& items = result["drafts"];
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const Json& item) {
                                 return !keys_.OwnsDraft(item.at("id"), call.Owner());
                               }),
                items.end());
  }
  if (call.operation.name == "training.runs" && result.contains("runs")) {
    std::set<std::string> owned;
    for (const auto& record : store_.LoadModelTrainingRunSummaries()) {
      if (RunOwner(record.payload_json) == call.Owner()) {
        owned.insert(record.id);
      }
    }
    auto& items = result["runs"];
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const Json& item) {
                                 return !owned.contains(item.at("id").get<std::string>());
                               }),
                items.end());
  }
}

nlohmann::json McpToolCalls::Receipt(const Call& call, const Json& result, const int status) {
  Json receipt{{"receipt_only", true},
               {"request_id", call.request_id},
               {"message",
                "The change has a recorded receipt. Read the returned object IDs with a bounded "
                "selection."}};
  const auto is_short = [](const Json& value) {
    return value.is_string() && value.get_ref<const std::string&>().size() <= 200;
  };
  for (const auto* field : {"draft", "run", "job", "plan", "block", "skill", "session"}) {
    if (result.contains(field) && result.at(field).is_object() &&
        result.at(field).contains("id") && is_short(result.at(field).at("id"))) {
      receipt[std::string(field) + "_id"] = result.at(field).at("id");
    }
  }
  for (const auto* field :
       {"id", "run_id", "job_id", "plan_id", "model_id", "session_id", "revision"}) {
    if (result.contains(field) &&
        (result.at(field).is_number() || is_short(result.at(field)))) {
      receipt[field] = result.at(field);
    }
  }
  if (call.arguments.contains("id")) {
    receipt["target_id"] = call.arguments.at("id");
  }
  return {{"operation", call.operation.name},
          {"status_code", status},
          {"data", receipt},
          {"pages", Json::array()}};
}

}  // namespace naim::controller

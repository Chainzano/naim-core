#include "naim/api/mcp/mcp_http.h"
#include "naim/api/auth/auth_request_credentials.h"
#include "naim/api/http/route_actions.h"
#include "naim/api/mcp/mcp_operations.h"
#include "naim/control/auth/mcp_keys.h"
#include "naim/control/infra/controller_composition_support.h"
#include "naim/control/training/training_artifact_cleanup.h"
#include "naim/control/training/training_budget.h"
#include "naim/http/http_message_support.h"
#include "naim/http/http_request_reader.h"
#include "naim/operations/operation_registry.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include "naim/state/sqlite_store_support.h"
#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace naim::controller {
namespace {
using Json = nlohmann::json;
using Statement = naim::SqliteStatement;

enum class Action {
  kAuthorize,
  kInvoke,
  kCatalog,
  kSkill,
  kList,
  kIssue,
  kRead,
  kUpdate,
  kImpact,
  kAudit,
  kRotate,
  kRevoke,
};

HttpResponse Reply(int status, const Json &body) {
  return naim::controller::HttpMessageSupport::BuildJsonResponse(
      status, body,
      {{"Cache-Control", "no-store"}, {"X-Content-Type-Options", "nosniff"}});
}
Json Body(const HttpRequest &request) {
  if (request.body.size() > 2 * 1024 * 1024)
    throw std::invalid_argument("Use a request smaller than 2 MiB.");
  return request.body.empty() ? Json::object() : Json::parse(request.body);
}
bool PersonalWrite(const HttpRequest &request, AuthSupportService &auth) {
  if (request.method == "GET")
    return true;
  const auto origin = request.headers.find("origin");
  if (origin != request.headers.end() &&
      origin->second != naim::controller::HttpRequestReader::WebAuthnOrigin(request))
    return false;
  const auto type = request.headers.find("content-type");
  return type != request.headers.end() &&
         type->second.starts_with("application/json");
}
void StopKeyRuns(ControllerStore &store, const std::string &id, int owner,
                 const McpDispatch &dispatch) {
  TrainingArtifactCleanup(store).ReconcileKeyAccess();
  for (const auto &record : store.LoadModelTrainingRuns(true)) {
    const auto run = Json::parse(record.payload_json);
    if (run.value("mcp_key_id", std::string{}) != id ||
        run.value("workflow_finished", false))
      continue;
    HttpRequest stop;
    stop.method = "POST";
    stop.path = "/api/v1/training/runs/" + record.id + "/stop";
    stop.body = "{}";
    stop.headers["content-type"] = "application/json";
    stop.mcp_identity = McpRequestIdentity{owner, id};
    // The workflow pump also enforces this state after expiry or role changes.
    dispatch(stop);
  }
}
void CheckObjectOwner(ControllerStore &store, McpKeys &keys, const Json &key,
                      const std::string &operation, const Json &args) {
  if (!args.contains("id"))
    return;
  const std::string id = args.at("id");
  const int owner = key.at("owner_user_id");
  if (operation.starts_with("training.budget.")) {
    const auto budget = TrainingBudgetLedger(store.db_path()).Read(id);
    if (budget.at("owner_user_id") != owner &&
        budget.at("creator_user_id") != owner)
      throw std::out_of_range("Training budget not found for this owner.");
    return;
  }
  if (operation.starts_with("training.draft.") ||
      operation == "training.validate" || operation == "training.start") {
    if (!keys.OwnsDraft(id, owner))
      throw std::out_of_range("Training draft not found for this owner.");
  }
  if (operation.starts_with("training.") &&
      !operation.starts_with("training.draft.") &&
      operation != "training.start" && operation != "training.validate") {
    const bool job = operation == "training.metrics" ||
                     operation == "training.logs" ||
                     operation == "training.events";
    if (!job) {
      const auto record = store.LoadModelTrainingRun(id);
      if (!record || Json::parse(record->payload_json)
                         .value("operator", Json::object()).value("user_id", 0) != owner)
        throw std::out_of_range("Training object not found for this owner.");
      return;
    }
    bool found = false;
    for (const auto &record : store.LoadModelTrainingRunSummaries()) {
      const auto run = Json::parse(record.payload_json);
      if (run.value("operator", Json::object()).value("user_id", 0) != owner)
        continue;
      for (const auto &stage : run.at("stages"))
        for (const auto &job_id : stage.at("job_ids"))
          if (job_id == id)
            found = true;
      if (found) break;
    }
    if (!found)
      throw std::out_of_range("Training object not found for this owner.");
  }
}
void FilterOwned(Json &result, ControllerStore &store, McpKeys &keys,
                 const Json &key, const std::string &operation) {
  const int owner = key.at("owner_user_id");
  if (operation == "training.drafts" && result.contains("drafts")) {
    auto &items = result["drafts"];
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const Json &item) {
                                 return !keys.OwnsDraft(item.at("id"), owner);
                               }),
                items.end());
  }
  if (operation == "training.runs" && result.contains("runs")) {
    std::set<std::string> owned;
    for (const auto &record : store.LoadModelTrainingRunSummaries())
      if (Json::parse(record.payload_json).value("operator", Json::object())
              .value("user_id", 0) == owner)
        owned.insert(record.id);
    auto &items = result["runs"];
    items.erase(std::remove_if(items.begin(), items.end(),
                               [&](const Json &item) {
                                 return !owned.contains(item.at("id").get<std::string>());
                               }),
                items.end());
  }
}
Json Discover(const Json &key, const Json &input, bool description) {
  Json items = Json::array();
  const auto module = input.value("module", std::string{});
  const auto query = input.value("query", std::string{});
  const auto operation = input.value("operation", std::string{});
  for (const auto &candidate : operations::OperationRegistry::All()) {
    if (!McpOperationAllowed(key, candidate))
      continue;
    if (!module.empty() && candidate.module != module)
      continue;
    if (!operation.empty() && candidate.name != operation)
      continue;
    if (!query.empty() && candidate.name.find(query) == std::string::npos &&
        candidate.description.find(query) == std::string::npos)
      continue;
    auto item = McpOperationDescription(candidate);
    if (!description)
      item.erase("input_schema");
    items.push_back(std::move(item));
  }
  if (description && items.empty())
    throw std::out_of_range(
        "The requested operation is not available to this key.");
  return McpCompactResult({{"operations", items}},
                          input.value("options", Json::object()));
}
} // namespace

std::optional<HttpResponse> HandleMcpRequest(const std::string &database,
                                             AuthSupportService &auth,
                                             const RoutedRequest &routed,
                                             const McpDispatch &dispatch) {
  static const RouteActions<Action> actions{
      {"mcp-transport.authorize", Action::kAuthorize},
      {"mcp-transport.invoke", Action::kInvoke},
      {"keys.mcp.catalog", Action::kCatalog},
      {"keys.mcp.skill", Action::kSkill},
      {"keys.mcp.list", Action::kList},
      {"keys.mcp.create", Action::kIssue},
      {"keys.mcp.read", Action::kRead},
      {"keys.mcp.update", Action::kUpdate},
      {"keys.mcp.impact", Action::kImpact},
      {"keys.mcp.audit", Action::kAudit},
      {"keys.mcp.rotate", Action::kRotate},
      {"keys.mcp.revoke", Action::kRevoke},
  };
  const auto *path = actions.FindPath(routed);
  if (path == nullptr)
    return std::nullopt;
  const auto &request = routed.http();
  // nullptr: a wrong method for the path.
  const auto *action = actions.Find(routed);
  const auto is = [action](Action kind) {
    return action != nullptr && *action == kind;
  };
  ControllerStore store(database);
  store.Initialize();
  McpKeys keys(database);
  try {
    if (*path == Action::kAuthorize || *path == Action::kInvoke) {
      if (action == nullptr)
        return Reply(405, {{"code", "method_not_allowed"}});
      const auto authorization = request.headers.find("authorization");
      if (authorization == request.headers.end() ||
          !authorization->second.starts_with("Bearer "))
        return Reply(401, {{"code", "mcp_key_required"}});
      Json key;
      try {
        key = keys.Authenticate(authorization->second.substr(7));
      } catch (const McpKeyAuthenticationError &) {
        return Reply(401, {{"code", "mcp_key_invalid"}});
      }
      if (*path == Action::kAuthorize)
        return Reply(200, {{"principal",
                            {{"key_id", key.at("id")},
                             {"owner_user_id", key.at("owner_user_id")},
                             {"permissions", key.at("permissions")},
                             {"revision", key.at("revision")},
                             {"gpu_limit_hours", key.at("gpu_limit_hours")},
                             {"usage", key.at("usage")}}}});
      const auto input = Body(request);
      const std::string tool = input.at("tool");
      if (tool == "naim_discover" || tool == "naim_describe")
        return Reply(200, Discover(key, input, tool == "naim_describe"));
      if (tool != "naim_read" && tool != "naim_apply")
        return Reply(422, {{"code", "unknown_tool"}});
      const std::string name = input.at("operation");
      const auto *found = operations::OperationRegistry::Find(name);
      if (!found || !McpOperationAllowed(key, *found)) {
        keys.Audit(key.at("id"), name, "", 403);
        return Reply(403, {{"code", "operation_forbidden"}});
      }
      const bool manage = found->apply;
      if ((tool == "naim_apply") != manage)
        return Reply(422,
                     {{"code", "use_read_or_apply_for_the_operation_kind"}});
      auto args = input.value("arguments", Json::object());
      auto native = McpOperationRequest(*found, args);
      if (name == "training.runs" &&
          !input.value("options", Json::object()).value("detail", false))
        native.query_params["view"] = "summary";
      CheckObjectOwner(store, keys, key, name, args);
      native.mcp_identity =
          McpRequestIdentity{key.at("owner_user_id"), key.at("id"), !manage};
      native.remote_address = request.remote_address;
      // Never forward browser cookies, caller identity headers or credentials.
      if (name == "training.draft.create" || name == "training.draft.update" ||
          name == "training.plan.create") {
        auto body = Json::parse(native.body);
        body["operator_username"] =
            store.LoadUserById(key.at("owner_user_id"))->username;
        body.erase("mcp_key_id");
        body.erase("owner_user_id");
        native.body = body.dump();
      }
      Json deleting_model;
      if (name == "models.delete") {
        HttpRequest list;
        list.path = "/api/v1/model-library";
        list.mcp_identity = native.mcp_identity;
        const auto response = dispatch(list);
        if (response.status_code != 200)
          return response;
        const auto models = Json::parse(response.body).at("items");
        const auto id = args.at("body").at("model_id");
        const auto model =
            std::find_if(models.begin(), models.end(),
                         [&](const Json &item) { return item.at("id") == id; });
        if (model == models.end())
          throw std::out_of_range("Model not found.");
        deleting_model = *model;
        native.body = Json{{"path", model->at("path")}}.dump();
      }
      const std::string request_id =
          manage ? input.at("request_id").get<std::string>() : std::string{};
      if (manage && (request_id.empty() || request_id.size() > 128))
        throw std::invalid_argument(
            "Use a stable request_id of 1 to 128 bytes for each change.");
      const auto fingerprint = naim::ComputeSha256Hex(
          Json{{"operation", name}, {"arguments", args}}.dump());
      if (name == "training.start" || name == "training.validate") {
        HttpRequest read;
        read.path =
            "/api/v1/training/drafts/" + args.at("id").get<std::string>();
        read.mcp_identity = native.mcp_identity;
        const auto current = dispatch(read);
        if (current.status_code != 200)
          return current;
        const auto draft = Json::parse(current.body).at("draft");
        const auto fresh_key = keys.Read(key.at("id"));
        const auto used =
            fresh_key.at("usage").at("used_gpu_ms").get<std::int64_t>();
        const auto reserved =
            fresh_key.at("usage").at("reserved_gpu_ms").get<std::int64_t>();
        const auto remaining = fresh_key.at("gpu_limit_hours").get<double>() -
                               (used + reserved) / 3600000.0;
        if (draft.value("gpu_budget_hours", 0.0) > remaining + 1e-9)
          return Reply(422,
                       {{"code", "key_gpu_allowance_exceeded"},
                        {"remaining_gpu_hours", std::max(0.0, remaining)}});
        for (const auto &block : draft.at("graph").at("nodes")) {
          if (block.at("type") != "release_workspaces" &&
              block.at("type") != "cleanup_artifacts")
            continue;
          const auto settings = block.value("settings", Json::object());
          if (!settings.value("enabled", true))
            continue;
          if (fresh_key.value("model_delete", std::string("none")) == "none")
            return Reply(403, {{"code", "training_cleanup_not_permitted"}});
          const auto source = settings.value("options", Json::object())
                                  .value("source_run", std::string{});
          if (!source.empty() && fresh_key.at("model_delete") != "all") {
            const auto record = store.LoadModelTrainingRun(source);
            if (!record || Json::parse(record->payload_json)
                                   .value("mcp_key_id", std::string{}) !=
                               key.at("id").get<std::string>())
              return Reply(
                  403,
                  {{"code", "cleanup_requires_a_run_created_by_this_key"}});
          }
        }
      }
      if (manage) {
        const auto claim =
            keys.ClaimRequest(key.at("id"), request_id, fingerprint);
        if (claim.at("state") == "completed")
          return Reply(200, claim.at("response"));
        if (claim.at("state") != "claimed")
          return Reply(409,
                       {{"code", "request_in_progress_or_needs_reconciliation"},
                        {"message", "Read the target state before retrying. Do "
                                    "not issue a new change ID blindly."}});
      }
      // An exception or a server error leaves no recorded result; release the
      // claim so that a retry with the same request_id runs the change.
      struct PendingClaim {
        McpKeys &keys;
        std::string key_id, request_id;
        bool active;
        ~PendingClaim() {
          if (!active)
            return;
          try {
            keys.ReleaseRequest(key_id, request_id);
          } catch (...) {
          }
        }
      } pending{keys, key.at("id").get<std::string>(), request_id, manage};
      auto response = [&]() {
        TrainingArtifactCleanup cleanup(store);
        if (name == "models.deletion.status") {
          const auto &body = args.at("body");
          return Reply(
              200, cleanup.ReadOwned(body.at("plan_id"), body.at("run_id"),
                                     key.at("owner_user_id"), key.at("id")));
        }
        if (name == "models.delete" &&
            deleting_model.contains("source_run_id") &&
            !deleting_model.value("sha256", std::string{}).empty()) {
          const auto run =
              store.LoadModelTrainingRun(deleting_model.at("source_run_id"));
          if (!run)
            throw std::out_of_range("The source training run is unavailable.");
          const auto plan = cleanup.Plan(Json::parse(run->payload_json), "",
                                         key.at("owner_user_id"), key.at("id"),
                                         true, "", deleting_model.at("sha256"));
          if (plan.at("plan").at("targets").empty())
            return Reply(409,
                         {{"code", "model_has_protected_or_unreleased_copies"},
                          {"preview", plan}});
          auto result = cleanup.Enqueue(plan.at("plan").at("id"),
                                        key.at("owner_user_id"), key.at("id"));
          result["run_id"] = run->id;
          return Reply(202, result);
        }
        return dispatch(native);
      }();
      // The module answered: the change is done or refused. A later failure
      // must keep the claim pending for reconciliation.
      if (response.status_code < 500)
        pending.active = false;
      auto result = Json::parse(response.body, nullptr, false);
      if (result.is_discarded())
        result = {{"message", "The module did not return JSON."}};
      if (response.status_code < 300 && result.contains("draft") &&
          (name == "training.draft.create" || name == "training.plan.create"))
        keys.OwnDraft(result.at("draft").at("id"), key.at("id"),
                      key.at("owner_user_id"));
      FilterOwned(result, store, keys, key, name);
      if (name == "storage.resources") {
        Json storage{
            {"datasets", result.value("datasets", Json::array())},
            {"storage_nodes", result.value("storage_nodes", Json::array())}};
        for (const auto *field : {"native_sources", "artifacts"}) {
          storage[field] = Json::array();
          for (const auto &item : result.value(field, Json::array()))
            if (item.value("kind", std::string{}) == "dataset")
              storage[field].push_back(item);
        }
        result = std::move(storage);
      }

      if (!input.value("options", Json::object()).value("detail", false)) {
        const auto summarize = [&](const char *collection,
                                   std::initializer_list<const char *> fields) {
          if (!result.contains(collection) || !result.at(collection).is_array())
            return;
          for (auto &item : result[collection]) {
            Json summary = Json::object();
            for (const auto *field : fields)
              if (item.contains(field))
                summary[field] = item.at(field);
            item = std::move(summary);
          }
        };
        if (name == "models.list")
          summarize("items", {"id", "name", "kind", "format", "quantization",
                              "size_bytes", "node_name", "path", "sha256",
                              "source_run_id", "model_status", "copy_available",
                              "automatic_selection_eligible", "deletable",
                              "metadata", "metadata_revision"});
        if (name == "models.list" || name == "models.jobs")
          summarize("jobs",
                    {"id", "model_id", "job_kind", "node_name", "status",
                     "phase", "bytes_done", "bytes_total", "error_message",
                     "can_stop", "can_resume", "can_delete", "can_hide"});
        if (name == "skills.list")
          summarize("skills", {"id", "name", "group_path", "kind",
                               "usage_summary", "current_version",
                               "blocked_reason", "review_status", "internal",
                               "plane_names"});
      }

      if ((name == "training.resources" || name == "storage.resources") &&
          !input.value("options", Json::object()).value("detail", false)) {
        for (const auto *collection :
             {"models", "datasets", "artifacts", "checkpoint_jobs",
              "native_sources", "packages", "completed_runs"}) {
          if (!result.contains(collection) || !result.at(collection).is_array())
            continue;
          for (auto &item : result[collection]) {
            Json summary;
            for (const auto *field :
                 {"id", "name", "kind", "format", "sha256", "size_bytes",
                  "file_count", "node_name", "storage_node", "source_run_id",
                  "source_run_name", "job_id", "connected", "available",
                  "lifecycle", "calibrated", "dataset_id", "dataset_version"})
              if (item.contains(field))
                summary[field] = item.at(field);
            if (item.contains("artifact"))
              for (const auto *field :
                   {"kind", "format", "sha256", "size_bytes"})
                if (item.at("artifact").contains(field))
                  summary[field] = item.at("artifact").at(field);
            if (item.contains("replicas")) {
              summary["locations"] = Json::array();
              for (const auto &copy : item.at("replicas"))
                summary["locations"].push_back(
                    {{"node_name", copy.at("node_name")},
                     {"state", copy.at("state")}});
            }
            item = std::move(summary);
          }
        }
      }
      if ((name == "training.plans" && result.contains("plans")) ||
          (name == "training.executors" && result.contains("executors"))) {
        const auto options = input.value("options", Json::object());
        const auto type = options.value("type", std::string{});
        auto &items = result[name == "training.plans" ? "plans" : "executors"];
        if (!type.empty())
          items.erase(std::remove_if(items.begin(), items.end(),
                                     [&](const Json &item) {
                                       return item.value("id", std::string{}) !=
                                              type;
                                     }),
                      items.end());
        if (!options.value("detail", false))
          for (auto &item : items) {
            Json summary;
            for (const auto *field :
                 {"id", "label", "description", "available",
                  "budget_hint_hours", "version", "families", "image"})
              if (item.contains(field))
                summary[field] = item.at(field);
            if (item.contains("operations")) {
              summary["operations"] = Json::array();
              for (const auto &operation : item.at("operations"))
                summary["operations"].push_back(operation.at("id"));
            }
            item = std::move(summary);
          }
      }
      if (name == "training.blocks" && result.contains("blocks")) {
        const auto options = input.value("options", Json::object());
        const auto type = options.value("type", std::string{});
        auto &blocks = result["blocks"];
        if (!type.empty()) {
          blocks.erase(std::remove_if(
                           blocks.begin(), blocks.end(),
                           [&](const Json &block) {
                             return block.value("type", std::string{}) != type;
                           }),
                       blocks.end());
        }
        if (!options.value("detail", false))
          for (auto &block : blocks) {
            Json summary;
            for (const auto *field : {"type", "title", "description",
                                      "category", "inputs", "outputs"})
              if (block.contains(field))
                summary[field] = block.at(field);
            block = std::move(summary);
          }
      }

      // Full graphs and executor manifests are opt-in. Progress reads remain
      // small.
      const auto options = input.value("options", Json::object());
      if (!options.value("detail", false) && result.contains("run")) {
        result["run"].erase("graph");
        result["run"].erase("executors");
        result["run"].erase("catalogue");
        if (result["run"].contains("stages"))
          for (auto &stage : result["run"]["stages"]) {
            Json summary;
            for (const auto *field :
                 {"key", "label", "type", "status", "phase", "job_id",
                  "job_ids", "attempt", "reused", "manual_status",
                  "progress_percent", "latest_metrics", "error_message",
                  "budget_wait", "resource_wait", "cleanup_plan_id"})
              if (stage.contains(field))
                summary[field] = stage.at(field);
            if (stage.contains("result")) {
              summary["result"] = Json::object();
              for (const auto *field :
                   {"sha256", "kind", "format", "complete", "library_run_id",
                    "library_name", "workflow_result_id", "selection", "goal"})
                if (stage.at("result").contains(field))
                  summary["result"][field] = stage.at("result").at(field);
            }
            if (stage.contains("cleanup_progress")) {
              summary["cleanup_progress"] = Json::object();
              for (const auto *field : {"plan_id", "state", "complete"})
                if (stage.at("cleanup_progress").contains(field))
                  summary["cleanup_progress"][field] =
                      stage.at("cleanup_progress").at(field);
            }
            stage = std::move(summary);
          }
      }
      if (name == "training.results" && !options.value("detail", false) &&
          result.contains("results")) {
        for (auto &item : result["results"]) {
          if (!item.contains("result") || !item.at("result").is_object())
            continue;
          const auto full = item.at("result");
          Json summary = Json::object();
          for (const auto *field :
               {"sha256", "kind", "format", "complete", "library_run_id",
                "library_name", "workflow_result_id", "selection", "goal",
                "model_status", "missing_measurements"})
            if (full.contains(field))
              summary[field] = full.at(field);
          summary["detail_fields"] = Json::array();
          for (const auto &[field, value] : full.items())
            summary["detail_fields"].push_back(field);
          item["result"] = std::move(summary);
        }
      }
      auto result_options = options;
      if (response.status_code >= 400)
        result_options.erase("select");
      Json output = McpCompactResult(result, result_options);
      output["status_code"] = response.status_code;
      output["operation"] = name;
      if (manage && output.dump().size() > 65536) {
        Json receipt{{"receipt_only", true},
                     {"request_id", request_id},
                     {"message",
                      "The change has a recorded receipt. Read the returned "
                      "object IDs with a bounded selection."}};
        for (const auto *field :
             {"draft", "run", "job", "plan", "block", "skill"})
          if (result.contains(field) && result.at(field).is_object() &&
              result.at(field).contains("id")) {
            const auto id = result.at(field).at("id");
            if (id.is_string() && id.get<std::string>().size() <= 200)
              receipt[std::string(field) + "_id"] = id;
          }
        for (const auto *field :
             {"id", "run_id", "job_id", "plan_id", "model_id", "revision"})
          if (result.contains(field) &&
              (result.at(field).is_number() ||
               (result.at(field).is_string() &&
                result.at(field).get<std::string>().size() <= 200)))
            receipt[field] = result.at(field);
        if (args.contains("id"))
          receipt["target_id"] = args.at("id");
        output = {{"operation", name},
                  {"status_code", response.status_code},
                  {"data", receipt},
                  {"pages", Json::array()}};
      }
      keys.Audit(key.at("id"), name, args.value("id", std::string{}),
                 response.status_code);
      if (manage && response.status_code < 500)
        keys.FinishRequest(key.at("id"), request_id, output);
      if (output.dump().size() > 65536)
        return Reply(
            413, {{"code", "result_too_large"},
                  {"message",
                   "Select JSON pointer fields and use a smaller page. The "
                   "change, if any, is already recorded under request_id."}});
      return Reply(200, output);
    }
    const auto session = auth.AuthenticateControllerUserSession(store, naim::controller::AuthRequestCredentials::From(request));
    if (!session || session->second.session_kind != "web")
      return Reply(401, {{"code", "personal_browser_session_required"}});
    // A login link session cannot issue, change or revoke access keys.
    if (session->second.login_link_id > 0 && request.method != "GET")
      return Reply(403, {{"code", "login_link_session_restricted"}});
    if (!PersonalWrite(request, auth))
      return Reply(403, {{"code", "same_origin_json_required"}});
    const int owner = session->first.id;
    const bool admin = session->first.role == "admin";
    if (is(Action::kCatalog))
      return Reply(200, {{"modules", McpKeys::Modules()},
                         {"owner_role", session->first.role},
                         {"owner_user_id", owner}});
    if (is(Action::kSkill)) {
      const char *configured = std::getenv("NAIM_MCP_SKILL_ARCHIVE");
      std::ifstream file(
          configured && *configured ? configured : "/runtime/mcp/naim-mcp.zip",
          std::ios::binary);
      if (!file)
        return Reply(503, {{"code", "skill_archive_unavailable"}});
      std::ostringstream data;
      data << file.rdbuf();
      return HttpResponse{
          200,
          "application/zip",
          data.str(),
          {{"Cache-Control", "no-store"},
           {"Content-Disposition", "attachment; filename=naim-mcp.zip"},
           {"X-Content-Type-Options", "nosniff"}}};
    }
    if (*path == Action::kList || *path == Action::kIssue) {
      if (is(Action::kList))
        return Reply(
            200,
            {{"keys", keys.List(owner, admin && request.query_params.contains(
                                                    "all"))}});
      if (is(Action::kIssue))
        return Reply(201, keys.Issue(owner, Body(request)));
      return Reply(405, {{"code", "method_not_allowed"}});
    }
    if (*path != Action::kCatalog && *path != Action::kSkill) {
      const auto &id = routed.Argument("id");
      const auto key = keys.Read(id);
      if (key.at("owner_user_id") != owner && !admin)
        return Reply(404, {{"code", "key_not_found"}});
      if (is(Action::kImpact)) {
        Json active = Json::array();
        for (const auto &record : store.LoadModelTrainingRuns(true)) {
          const auto run = Json::parse(record.payload_json);
          if (run.value("mcp_key_id", std::string{}) == id &&
              !run.value("workflow_finished", false))
            active.push_back({{"id", record.id},
                              {"name", run.value("output_name", record.id)},
                              {"status", run.value("status", std::string{})}});
        }
        return Reply(200, {{"active_runs", active}});
      }
      if (is(Action::kAudit))
        return Reply(200, {{"items", keys.AuditList(id)}});
      if (is(Action::kRead))
        return Reply(200, {{"key", key}});
      // An administrator may revoke another user's key, but cannot obtain its
      // secret or broaden it.
      if (key.at("owner_user_id") != owner && *path != Action::kRevoke)
        return Reply(403, {{"code", "key_owner_required"}});
      if (is(Action::kRotate))
        return Reply(200, keys.Rotate(id));
      if (is(Action::kUpdate) || is(Action::kRevoke)) {
        auto input = Body(request);
        if (*action == Action::kRevoke) {
          input = {{"revision", key.at("revision")},
                   {"revoked", true},
                   {"enabled", false}};
        }
        const auto updated = keys.Update(id, input);
        if (!McpKeys::Allows(updated, "training", true))
          StopKeyRuns(store, id, key.at("owner_user_id"), dispatch);
        return Reply(200, {{"key", updated}});
      }
    }
    return Reply(404, {{"code", "mcp_route_not_found"}});
  } catch (const std::out_of_range &error) {
    return Reply(404, {{"code", "not_found"}, {"message", error.what()}});
  } catch (const Json::exception &) {
    return Reply(422, {{"code", "invalid_input"},
                       {"message", "Complete the fields from naim_describe or "
                                   "reload the key settings."}});
  } catch (const std::invalid_argument &error) {
    return Reply(422, {{"code", "invalid_input"}, {"message", error.what()}});
  } catch (const std::exception &) {
    return Reply(
        503,
        {{"code", "mcp_operation_unavailable"},
         {"message", "The module is unavailable or the request does not match "
                     "its schema. Read its current state before retrying."}});
  }
}
} // namespace naim::controller

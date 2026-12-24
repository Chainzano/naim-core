// Route-level characterization of the Training HTTP API.
//
// The suite sends a fixed sequence of requests through ControllerHttpRouter
// with the production Training route handlers. For each request it records the
// status code, the JSON shape of the body (keys and value types) and, for an
// error, the error code and message. The result must be equal to the golden
// file training_routes_characterization.golden.json next to this file.
//
// To write the golden file again, set NAIM_TRAINING_ROUTES_GOLDEN_UPDATE=1.
// Do this only when a change of the Training API behavior is intended.

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "default_settings.h"
#include "naim/api/http/controller_http_route_handlers.h"
#include "naim/api/http/controller_http_router.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/api/interaction/interaction_http_support.h"
#include "naim/api/training/training_controller_http.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/training/training_service.h"
#include "naim/http/controller_request_context.h"
#include "naim/http/http_message_support.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::HttpResponse;
using naim::controller::AuthSupportService;
using naim::controller::InteractionHttpService;
using naim::controller::InteractionHttpSupport;

namespace fs = std::filesystem;

namespace {

using nlohmann::json;

struct Step {
  std::string name;
  std::string caller;
  std::string method;
  std::string path;
  std::string body;
  std::map<std::string, std::string> captures;
};

class TrainingRouteRecorder final {
 public:
  explicit TrainingRouteRecorder(const fs::path& root)
      : root_(root),
        db_path_((root / "controller.sqlite").string()),
        artifacts_root_((root / "artifacts").string()),
        training_(request_support_, {}),
        interaction_(InteractionHttpSupport(runtime_, policy_, interaction_runtime_,
                                            naim::test::kDefaultSettings.control)),
        router_(db_path_, artifacts_root_, false, auth_, interaction_, health_, PreAuthHandlers(),
                PostAuthHandlers(training_), naim::test::kDefaultSettings, Deps()) {}

  void Seed() {
    naim::ControllerStore store(db_path_);
    store.Initialize();
    const auto admin = store.CreateBootstrapAdmin("admin");
    AddSession(store, admin.id, "admin");
    const auto invited = [&](const std::string& name, bool training) {
      store.CreateRegistrationInvite(admin.id, "invite-" + name, "2099-01-01 00:00:00");
      const auto user = store.CreateInvitedUser("invite-" + name, name);
      if (training) {
        store.SetTrainingOperator(user.id, true);
      }
      AddSession(store, user.id, name);
      return user.id;
    };
    const int operator_id = invited("operator", true);
    invited("other", true);
    invited("viewer", false);
    fs::create_directories(root_ / "models" / "base-model");
    const auto source_root = fs::path(artifacts_root_) / "training-dataset-sources";
    fs::create_directories(source_root);
    std::ofstream(source_root / "train.jsonl") << "{\"text\":\"hello\"}\n";
    std::ofstream(source_root / "chat.jsonl")
        << "{\"messages\":[{\"role\":\"user\",\"content\":\"hello\"},"
           "{\"role\":\"assistant\",\"content\":\"hi\"}]}\n";
    std::ofstream(source_root / "docs.md") << "# Note\n\nTraining data.\n";
    naim::RegisteredHostRecord host;
    host.node_name = "store-a";
    host.registration_state = "registered";
    host.session_state = "connected";
    host.storage_role_enabled = true;
    host.last_heartbeat_at = "2026-01-01 00:00:00";
    host.capabilities_json =
        R"({"storage_root":"/storage","runtime_capabilities":{"training_storage_browser":1}})";
    store.UpsertRegisteredHost(host);
    const json graph_run = {
        {"id", "graph-run"},
        {"output_name", "graph run"},
        {"control", "stopped"},
        {"operator", {{"user_id", operator_id}}},
        {"budget", {{"limit_hours", 24}}},
        {"graph",
         {{"nodes", json::array({{{"id", "check"}, {"type", "evaluate"}}})},
          {"edges", json::array()}}},
        {"stages",
         json::array({{{"key", "check"},
                       {"label", "Check"},
                       {"manual", true},
                       {"manual_status", "pending"},
                       {"job_ids", json::array()}}})}};
    store.UpsertModelTrainingRun({"graph-run", graph_run.dump()});
  }

  json Run(const std::vector<Step>& steps) {
    json records = json::array();
    for (const auto& step : steps) {
      HttpRequest request;
      request.method = step.method;
      const auto path = Expand(step.path);
      const auto query = path.find('?');
      request.path = path.substr(0, query);
      if (query != std::string::npos) {
        std::istringstream pairs(path.substr(query + 1));
        std::string pair;
        while (std::getline(pairs, pair, '&')) {
          const auto equals = pair.find('=');
          request.query_params[pair.substr(0, equals)] =
              equals == std::string::npos ? "" : pair.substr(equals + 1);
        }
      }
      request.body = Expand(step.body);
      request.headers["content-type"] = "application/json";
      request.headers["host"] = "naim.test";
      request.remote_address = "127.0.0.1";
      if (!step.caller.empty()) {
        request.headers["cookie"] = "naim.sid=training-routes-" + step.caller;
      }
      HttpResponse response;
      {
        const naim::controller::ControllerRequestContext::Scope scope(request);
        response = router_.HandleRequest(request);
      }
      const auto body = json::parse(response.body, nullptr, false);
      for (const auto& [name, pointer] : step.captures) {
        const json::json_pointer at(pointer);
        if (!body.is_discarded() && body.contains(at) && body.at(at).is_string()) {
          values_[name] = body.at(at).get<std::string>();
        } else if (!body.is_discarded() && body.contains(at) && body.at(at).is_number()) {
          values_[name] = body.at(at).dump();
        }
      }
      json record{{"step", step.name}, {"status", response.status_code}};
      if (body.is_discarded()) {
        record["content_type"] = response.content_type;
      } else {
        record["shape"] = Shape(body);
        if (body.is_object() && body.contains("status") && body.at("status").is_string()) {
          record["status_text"] = Normalize(body.at("status").get<std::string>());
        }
        if (response.status_code >= 400 && body.is_object()) {
          if (body.contains("error") && body.at("error").is_object()) {
            record["error"] = NormalizeStrings(body.at("error"));
          }
        }
      }
      records.push_back(record);
    }
    return records;
  }

 private:
  static void AddSession(naim::ControllerStore& store, int user_id, const std::string& name) {
    naim::AuthSessionRecord session;
    session.token_hash = naim::ComputeSha256Hex("training-routes-" + name);
    session.user_id = user_id;
    session.session_kind = "web";
    session.expires_at = "2099-01-01 00:00:00";
    store.InsertAuthSession(session);
  }

  static std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>>
  PreAuthHandlers() {
    std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>> handlers;
    handlers.push_back(
        std::make_unique<naim::controller::TrainingControllerExchangeRouteHandler>());
    return handlers;
  }

  static std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>>
  PostAuthHandlers(naim::controller::TrainingService& training) {
    std::vector<std::unique_ptr<naim::controller::IControllerHttpRouteHandler>> handlers;
    handlers.push_back(std::make_unique<naim::controller::TrainingHttpRouteHandler>(
        training, naim::test::kDefaultSettings));
    return handlers;
  }

  static naim::controller::ControllerHttpRouter::Deps Deps() {
    naim::controller::ControllerHttpRouter::Deps deps;
    deps.build_json_response = [](int status, const json& payload,
                                  const std::map<std::string, std::string>& headers) {
      return naim::controller::HttpMessageSupport::BuildJsonResponse(status, payload, headers);
    };
    return deps;
  }

  static json Shape(const json& value) {
    if (value.is_object()) {
      json shape = json::object();
      for (const auto& [key, item] : value.items()) {
        shape[key] = Shape(item);
      }
      return shape;
    }
    if (value.is_array()) {
      return value.empty() ? json::array() : json::array({Shape(value.front())});
    }
    if (value.is_string()) {
      return "string";
    }
    if (value.is_boolean()) {
      return "boolean";
    }
    if (value.is_number()) {
      return "number";
    }
    return "null";
  }

  std::string Expand(std::string text) const {
    for (const auto& name : {"budget", "upload", "job2", "job", "run", "pdraft", "draft", "plan", "prev", "rev"}) {
      const std::string marker = std::string("{") + name + "}";
      const auto found = values_.find(name);
      const std::string value = found == values_.end() ? std::string("unset-") + name
                                                       : found->second;
      for (auto at = text.find(marker); at != std::string::npos; at = text.find(marker)) {
        text.replace(at, marker.size(), value);
      }
    }
    const std::string root_marker = "{root}";
    for (auto at = text.find(root_marker); at != std::string::npos;
         at = text.find(root_marker)) {
      text.replace(at, root_marker.size(), root_.generic_string());
    }
    return text;
  }

  std::string Normalize(std::string text) const {
    const auto replace = [&](const std::string& from, const std::string& to) {
      if (from.empty()) {
        return;
      }
      for (auto at = text.find(from); at != std::string::npos; at = text.find(from, at)) {
        text.replace(at, from.size(), to);
        at += to.size();
      }
    };
    replace(root_.generic_string(), "<root>");
    replace(root_.string(), "<root>");
    for (const auto& [name, value] : values_) {
      if (value.size() >= 6) {
        replace(value, "<" + name + ">");
      }
    }
    return text;
  }

  json NormalizeStrings(const json& value) const {
    if (value.is_object()) {
      json result = json::object();
      for (const auto& [key, item] : value.items()) {
        result[key] = NormalizeStrings(item);
      }
      return result;
    }
    if (value.is_array()) {
      json result = json::array();
      for (const auto& item : value) {
        result.push_back(NormalizeStrings(item));
      }
      return result;
    }
    return value.is_string() ? json(Normalize(value.get<std::string>())) : value;
  }

  fs::path root_;
  std::string db_path_;
  std::string artifacts_root_;
  std::map<std::string, std::string> values_;
  naim::controller::ControllerRequestSupport request_support_;
  naim::controller::TrainingService training_;
  AuthSupportService auth_;
  naim::controller::ControllerRuntimeSupportService runtime_;
  naim::controller::DesiredStatePolicyService policy_;
  naim::controller::InteractionRuntimeSupportService interaction_runtime_;
  InteractionHttpService interaction_;
  naim::controller::ControllerHealthService health_;
  naim::controller::ControllerHttpRouter router_;
};

std::vector<Step> TrainingRouteSteps() {
  const std::string link = std::string(64, 'a');
  const std::string job_body =
      R"({"method":"sft_lora","runner_profile":"hf-trl-sft","model_id":"local-test-model",)"
      R"("base_model_path":"{root}/models/base-model","dataset_source":"{root}/artifacts/training-dataset-sources/train.jsonl",)"
      R"("dataset_format":"json","node_name":"train-node-a","output_root":"{root}/node-output",)"
      R"("training_config":{"dry_run":true,"max_seq_length":256}})";
  std::vector<Step> steps = {
      // Router access and the fallback.
      {"presets anonymous", "", "GET", "/api/v1/training/presets", "", {}},
      {"presets viewer", "viewer", "GET", "/api/v1/training/presets", "", {}},
      {"presets operator", "operator", "GET", "/api/v1/training/presets", "", {}},
      {"presets wrong method", "operator", "POST", "/api/v1/training/presets", "{}", {}},
      {"unknown route", "operator", "GET", "/api/v1/training/unknown", "", {}},
      {"viewer change", "viewer", "POST", "/api/v1/training/jobs", "{}", {}},
      // Preflight and datasets.
      {"preflight empty", "operator", "POST", "/api/v1/training/preflight", "{}", {}},
      {"preflight valid", "operator", "POST", "/api/v1/training/preflight",
       R"({"method":"sft_lora","runner_profile":"hf-trl-sft","base_model_path":"{root}/models/base-model",)"
       R"("dataset_source":"{root}/artifacts/training-dataset-sources/train.jsonl","dataset_format":"json",)"
       R"("training_config":{"dataset_text_field":"text","max_seq_length":64}})",
       {}},
      {"preflight bad json", "operator", "POST", "/api/v1/training/preflight", "{bad", {}},
      {"dataset inspect", "operator", "POST", "/api/v1/training/datasets/inspect",
       R"({"dataset_source":"{root}/artifacts/training-dataset-sources/chat.jsonl","dataset_format":"auto"})", {}},
      {"dataset inspect empty", "operator", "POST", "/api/v1/training/datasets/inspect", "{}",
       {}},
      {"dataset prepare", "operator", "POST", "/api/v1/training/datasets/prepare",
       R"({"dataset_source":"{root}/artifacts/training-dataset-sources/docs.md","output_name":"docs-prepared"})", {}},
      {"dataset prepare empty", "operator", "POST", "/api/v1/training/datasets/prepare", "{}",
       {}},
      // Jobs.
      {"jobs list empty", "operator", "GET", "/api/v1/training/jobs", "", {}},
      {"job create missing model", "operator", "POST", "/api/v1/training/jobs",
       R"({"dataset_source":"{root}/artifacts/training-dataset-sources/train.jsonl","node_name":"train-node-a"})", {}},
      {"job create bad runner", "operator", "POST", "/api/v1/training/jobs",
       R"({"runner_profile":"unknown-runner","base_model_path":"{root}/models/base-model",)"
       R"("dataset_source":"{root}/artifacts/training-dataset-sources/train.jsonl"})",
       {}},
      {"job create", "operator", "POST", "/api/v1/training/jobs", job_body, {{"job", "/job/id"}}},
      {"jobs list", "operator", "GET", "/api/v1/training/jobs", "", {}},
      {"jobs list other", "other", "GET", "/api/v1/training/jobs", "", {}},
      {"jobs delete all", "operator", "DELETE", "/api/v1/training/jobs", "", {}},
      {"job read", "operator", "GET", "/api/v1/training/jobs/{job}", "", {}},
      {"job read other", "other", "GET", "/api/v1/training/jobs/{job}", "", {}},
      {"job read missing", "operator", "GET", "/api/v1/training/jobs/missing-job", "", {}},
      {"job metrics", "operator", "GET", "/api/v1/training/jobs/{job}/metrics", "", {}},
      {"job logs", "operator", "GET", "/api/v1/training/jobs/{job}/logs", "", {}},
      {"job events", "operator", "GET", "/api/v1/training/jobs/{job}/events", "", {}},
      {"job unknown action", "operator", "POST", "/api/v1/training/jobs/{job}/unknown", "{}",
       {}},
      {"job inspection missing", "operator", "GET",
       "/api/v1/training/inspections/missing-job", "", {}},
      {"remote job change", "operator", "POST", "/api/v1/training/jobs/rc-remote/stop", "{}",
       {}},
      {"job stop", "operator", "POST", "/api/v1/training/jobs/{job}/stop", "{}", {}},
      {"job resume", "operator", "POST", "/api/v1/training/jobs/{job}/resume", "{}", {}},
      {"job stop again", "operator", "POST", "/api/v1/training/jobs/{job}/stop", "{}", {}},
      {"job hide", "operator", "POST", "/api/v1/training/jobs/{job}/hide", "{}", {}},
      {"job delete", "operator", "DELETE", "/api/v1/training/jobs/{job}", "", {}},
      {"job delete missing", "operator", "DELETE", "/api/v1/training/jobs/missing-job", "", {}},
      // Budgets.
      {"budgets anonymous", "", "GET", "/api/v1/training/budgets", "", {}},
      {"budgets viewer", "viewer", "GET", "/api/v1/training/budgets", "", {}},
      {"budgets operator", "operator", "GET", "/api/v1/training/budgets", "", {}},
      {"budget create", "operator", "POST", "/api/v1/training/budgets",
       R"({"name":"Characterization","limit_hours":8})", {{"budget", "/budget/id"}}},
      {"budget create bad", "operator", "POST", "/api/v1/training/budgets", R"({"name":""})",
       {}},
      {"budget create bad json", "operator", "POST", "/api/v1/training/budgets", "{bad", {}},
      {"budget update", "operator", "PUT", "/api/v1/training/budgets/{budget}",
       R"({"name":"Characterization 2","limit_hours":9})", {}},
      {"budget update other", "other", "PUT", "/api/v1/training/budgets/{budget}",
       R"({"name":"Taken","limit_hours":1})", {}},
      {"budget history", "operator", "GET", "/api/v1/training/budgets/{budget}/history", "", {}},
      {"budget leases", "operator", "GET", "/api/v1/training/budgets/{budget}/leases", "", {}},
      {"budget history other", "other", "GET", "/api/v1/training/budgets/{budget}/history", "",
       {}},
      {"budget history missing", "operator", "GET", "/api/v1/training/budgets/missing/history",
       "", {}},
      {"budgets admin", "admin", "GET", "/api/v1/training/budgets", "", {}},
      {"budget wrong method", "operator", "DELETE", "/api/v1/training/budgets/{budget}", "", {}},
      // Credentials.
      {"credentials operator", "operator", "GET", "/api/v1/training/credentials", "", {}},
      {"credentials admin", "admin", "GET", "/api/v1/training/credentials", "", {}},
      {"credential update operator", "operator", "PUT",
       "/api/v1/training/credentials/huggingface", "{}", {}},
      {"credential update bad", "admin", "PUT", "/api/v1/training/credentials/huggingface",
       "{}", {}},
      {"credential update unknown", "admin", "PUT", "/api/v1/training/credentials/unknown",
       R"({"token":"x"})", {}},
      // Uploads.
      {"uploads viewer", "viewer", "GET", "/api/v1/training/uploads", "", {}},
      {"uploads operator", "operator", "GET", "/api/v1/training/uploads", "", {}},
      {"upload create empty", "operator", "POST", "/api/v1/training/uploads", "{}", {}},
      {"upload read missing", "operator", "GET", "/api/v1/training/uploads/missing", "", {}},
      {"upload cancel missing", "operator", "DELETE", "/api/v1/training/uploads/missing", "",
       {}},
      {"upload command missing", "operator", "POST", "/api/v1/training/uploads/missing/complete",
       "{}", {}},
      {"uploads wrong method", "operator", "PUT", "/api/v1/training/uploads", "{}", {}},
      // Storage.
      {"storage browse empty", "operator", "POST", "/api/v1/training/storage/browse", "{}", {}},
      {"storage browse unknown node", "operator", "POST", "/api/v1/training/storage/browse",
       R"({"node_name":"missing-node"})", {}},
      {"storage list wrong method", "operator", "PUT", "/api/v1/training/storage/browse", "{}", {}},
      {"storage listing bad id", "operator", "GET", "/api/v1/training/storage/browse/abc", "", {}},
      {"storage listing missing", "operator", "GET", "/api/v1/training/storage/browse/123", "", {}},
      {"storage policy read", "operator", "GET", "/api/v1/training/storage/policy/node-a", "",
       {}},
      {"storage policy update", "admin", "PUT", "/api/v1/training/storage/policy/node-a", "{}",
       {}},
      {"storage policy update operator", "operator", "PUT",
       "/api/v1/training/storage/policy/node-a", "{}", {}},
      // Controller links.
      {"links anonymous", "", "GET", "/api/v1/training/controller-links", "", {}},
      {"links operator", "operator", "GET", "/api/v1/training/controller-links", "", {}},
      {"links admin", "admin", "GET", "/api/v1/training/controller-links", "", {}},
      {"link identity", "admin", "GET", "/api/v1/training/controller-links/identity", "", {}},
      {"link create empty", "admin", "POST", "/api/v1/training/controller-links", "{}", {}},
      {"link create operator", "operator", "POST", "/api/v1/training/controller-links", "{}",
       {}},
      {"link revoke missing", "admin", "DELETE", "/api/v1/training/controller-links/" + link, "",
       {}},
      {"link check missing", "admin", "POST",
       "/api/v1/training/controller-links/" + link + "/check", "{}", {}},
      {"link exchange get", "", "GET", "/api/v1/training/controller-links/exchange", "", {}},
      {"link exchange empty", "", "POST", "/api/v1/training/controller-links/exchange", "{}", {}},
      // Workflow resources.
      {"plans", "operator", "GET", "/api/v1/training/plans", "", {{"plan", "/plans/0/id"}}},
      {"artifacts", "operator", "GET", "/api/v1/training/artifacts", "", {}},
      {"executors", "operator", "GET", "/api/v1/training/executors", "", {}},
      {"executor register operator", "operator", "PUT", "/api/v1/training/executors/demo", "{}",
       {}},
      {"executor register bad", "admin", "PUT", "/api/v1/training/executors/demo", "{}", {}},
      {"executors wrong method", "admin", "POST", "/api/v1/training/executors", "{}", {}},
      {"blocks", "operator", "GET", "/api/v1/training/blocks", "", {}},
      {"resources", "operator", "GET", "/api/v1/training/resources", "", {}},
      {"runtime read", "operator", "GET", "/api/v1/training/runtime", "", {}},
      {"runtime update operator", "operator", "PUT", "/api/v1/training/runtime", "{}", {}},
      {"runtime update bad", "admin", "PUT", "/api/v1/training/runtime", "{}", {}},
      {"runtime wrong method", "admin", "POST", "/api/v1/training/runtime", "{}", {}},
      // Drafts.
      {"drafts", "operator", "GET", "/api/v1/training/drafts", "", {}},
      {"draft create empty", "operator", "POST", "/api/v1/training/drafts", "{}",
       {{"draft", "/draft/id"}, {"rev", "/draft/revision"}}},
      {"draft read", "operator", "GET", "/api/v1/training/drafts/{draft}", "", {}},
      {"draft read other", "other", "GET", "/api/v1/training/drafts/{draft}", "", {}},
      {"draft estimate", "operator", "GET", "/api/v1/training/drafts/{draft}/estimate", "", {}},
      {"draft update", "operator", "PATCH", "/api/v1/training/drafts/{draft}", "{}", {}},
      {"draft update saved", "operator", "PATCH", "/api/v1/training/drafts/{draft}",
       R"({"revision":{rev},"output_name":"saved"})", {}},
      {"draft validate", "operator", "POST", "/api/v1/training/drafts/{draft}/validate", "{}",
       {}},
      {"draft start", "operator", "POST", "/api/v1/training/drafts/{draft}/start", "{}", {}},
      {"draft read missing", "operator", "GET", "/api/v1/training/drafts/missing", "", {}},
      {"draft delete", "operator", "DELETE", "/api/v1/training/drafts/{draft}", "", {}},
      // Plan runs.
      {"plan start empty", "operator", "POST", "/api/v1/training/plans/{plan}", "{}", {}},
      {"plan start missing", "operator", "POST", "/api/v1/training/plans/missing", "{}", {}},
      {"plan draft", "operator", "POST", "/api/v1/training/plans/{plan}",
       R"({"output_name":"characterization","gpu_budget_hours":1,"parameters":{}})",
       {{"pdraft", "/draft/id"}, {"prev", "/draft/revision"}}},
      {"plan draft estimate", "operator", "GET", "/api/v1/training/drafts/{pdraft}/estimate", "",
       {}},
      {"plan draft validate", "operator", "POST", "/api/v1/training/drafts/{pdraft}/validate",
       R"({"revision":{prev}})", {}},
      {"plan draft start", "operator", "POST", "/api/v1/training/drafts/{pdraft}/start",
       R"({"revision":{prev}})", {}},
      {"plan start", "operator", "POST", "/api/v1/training/plans/{plan}",
       R"({"output_name":"characterization","gpu_budget_hours":1,)"
       R"("base_model_path":"{root}/models/base-model","dataset_source":"{root}/artifacts/training-dataset-sources/train.jsonl"})",
       {{"run", "/run/id"}}},
      // Runs.
      {"runs anonymous", "", "GET", "/api/v1/training/runs", "", {}},
      {"runs", "operator", "GET", "/api/v1/training/runs", "", {}},
      {"runs summary", "operator", "GET", "/api/v1/training/runs?view=summary", "", {}},
      {"run create empty", "operator", "POST", "/api/v1/training/runs", "{}", {}},
      {"job create for run", "operator", "POST", "/api/v1/training/jobs", job_body,
       {{"job2", "/job/id"}}},
      {"run create bad stage", "operator", "POST", "/api/v1/training/runs",
       R"({"id":"char-run","output_name":"characterization","stages":[{"key":"a b","label":""}]})",
       {}},
      {"run create", "operator", "POST", "/api/v1/training/runs",
       R"({"id":"char-run","output_name":"characterization","stages":[)"
       R"({"key":"train","label":"Train","job_ids":["{job2}"]},)"
       R"({"key":"review","label":"Review","manual":true,"confirmation_required":true}]})",
       {{"run", "/run/id"}}},
      {"run create again", "operator", "POST", "/api/v1/training/runs",
       R"({"id":"char-run","output_name":"characterization","stages":[{"key":"x","label":"X"}]})",
       {}},
      {"runs wrong method", "operator", "PUT", "/api/v1/training/runs", "{}", {}},
      {"run read", "operator", "GET", "/api/v1/training/runs/{run}", "", {}},
      {"run read other", "other", "GET", "/api/v1/training/runs/{run}", "", {}},
      {"run read missing", "operator", "GET", "/api/v1/training/runs/missing", "", {}},
      {"run rename empty", "operator", "PATCH", "/api/v1/training/runs/{run}", "{}", {}},
      {"run rename", "operator", "PATCH", "/api/v1/training/runs/{run}",
       R"({"output_name":"renamed"})", {}},
      {"run stage missing", "operator", "PATCH", "/api/v1/training/runs/{run}/stages/missing",
       "{}", {}},
      {"run stage review", "operator", "PATCH", "/api/v1/training/runs/{run}/stages/review",
       R"({"manual_status":"completed"})", {}},
      {"run stage confirm", "operator", "PATCH", "/api/v1/training/runs/{run}/stages/review",
       R"({"confirmed":true})", {}},
      {"run snapshot", "operator", "GET", "/api/v1/training/runs/{run}/snapshot", "", {}},
      {"run results", "operator", "GET", "/api/v1/training/runs/{run}/results", "", {}},
      {"run notifications", "operator", "GET", "/api/v1/training/runs/{run}/notifications", "",
       {}},
      {"run snapshot missing", "operator", "GET", "/api/v1/training/runs/missing/snapshot", "",
       {}},
      {"run storage status", "operator", "GET", "/api/v1/training/runs/{run}/storage/status", "",
       {}},
      {"run storage status other", "other", "GET", "/api/v1/training/runs/{run}/storage/status",
       "", {}},
      {"run storage retention", "operator", "GET",
       "/api/v1/training/runs/{run}/storage/retention", "", {}},
      {"run storage plan", "operator", "POST", "/api/v1/training/runs/{run}/storage/plan", "{}",
       {}},
      {"run cleanup plan", "operator", "POST", "/api/v1/training/runs/{run}/cleanup/plan", "{}",
       {}},
      {"run cleanup status", "operator", "POST", "/api/v1/training/runs/{run}/cleanup/status",
       "{}", {}},
      {"run cleanup missing", "operator", "POST", "/api/v1/training/runs/missing/cleanup/plan",
       "{}", {}},
      {"runs compare empty", "operator", "POST", "/api/v1/training/runs/compare", "{}", {}},
      {"runs compare", "operator", "POST", "/api/v1/training/runs/compare",
       R"({"run_ids":["{run}","missing"]})", {}},
      {"run unknown action", "operator", "POST", "/api/v1/training/runs/{run}/unknown", "{}", {}},
      {"run hide active", "operator", "POST", "/api/v1/training/runs/{run}/hide", "{}", {}},
      {"run stop", "operator", "POST", "/api/v1/training/runs/{run}/stop", "{}", {}},
      {"run stop other", "other", "POST", "/api/v1/training/runs/{run}/stop", "{}", {}},
      {"run resume", "operator", "POST", "/api/v1/training/runs/{run}/resume", "{}", {}},
      {"run fail", "operator", "POST", "/api/v1/training/runs/{run}/fail", "{}", {}},
      {"run recover", "operator", "POST", "/api/v1/training/runs/{run}/blocks/stage/recover",
       "{}", {}},
      {"run hide", "operator", "POST", "/api/v1/training/runs/{run}/hide", "{}", {}},
      {"runs after hide", "operator", "GET", "/api/v1/training/runs", "", {}},
      // A workflow run with a graph and an owner.
      {"graph run read", "operator", "GET", "/api/v1/training/runs/graph-run", "", {}},
      {"graph run snapshot", "operator", "GET", "/api/v1/training/runs/graph-run/snapshot", "",
       {}},
      {"graph run results", "operator", "GET", "/api/v1/training/runs/graph-run/results", "",
       {}},
      {"graph run notifications", "operator", "GET",
       "/api/v1/training/runs/graph-run/notifications", "", {}},
      {"graph run storage status", "operator", "GET",
       "/api/v1/training/runs/graph-run/storage/status", "", {}},
      {"graph run storage status other", "other", "GET",
       "/api/v1/training/runs/graph-run/storage/status", "", {}},
      {"graph run storage status admin", "admin", "GET",
       "/api/v1/training/runs/graph-run/storage/status", "", {}},
      {"graph run storage retention", "operator", "GET",
       "/api/v1/training/runs/graph-run/storage/retention", "", {}},
      {"graph run storage retention update", "operator", "POST",
       "/api/v1/training/runs/graph-run/storage/retention", "{}", {}},
      {"graph run storage plan", "operator", "POST",
       "/api/v1/training/runs/graph-run/storage/plan", "{}", {}},
      {"graph run storage execute", "operator", "POST",
       "/api/v1/training/runs/graph-run/storage/execute", "{}", {}},
      {"graph run storage cancel", "operator", "POST",
       "/api/v1/training/runs/graph-run/storage/cancel", "{}", {}},
      {"graph run storage unknown", "operator", "POST",
       "/api/v1/training/runs/graph-run/storage/unknown", "{}", {}},
      {"graph run cleanup plan", "operator", "POST",
       "/api/v1/training/runs/graph-run/cleanup/plan", "{}", {}},
      {"graph run cleanup execute", "operator", "POST",
       "/api/v1/training/runs/graph-run/cleanup/execute", "{}", {}},
      {"graph run cleanup status", "operator", "POST",
       "/api/v1/training/runs/graph-run/cleanup/status", R"({"plan_id":"missing"})", {}},
      {"graph run cleanup other", "other", "POST",
       "/api/v1/training/runs/graph-run/cleanup/plan", "{}", {}},
      {"graph runs compare", "operator", "POST", "/api/v1/training/runs/compare",
       R"({"run_ids":["graph-run","char-run"]})", {}},
      {"graph run recover", "operator", "POST",
       "/api/v1/training/runs/graph-run/blocks/stage/recover", "{}", {}},
      {"graph run recover other", "other", "POST",
       "/api/v1/training/runs/graph-run/blocks/stage/recover", "{}", {}},
      // Storage with a registered storage node.
      {"storage browse node", "operator", "POST", "/api/v1/training/storage/browse",
       R"({"node_name":"store-a","relative_path":"data"})", {}},
      {"storage browse hidden path", "operator", "POST", "/api/v1/training/storage/browse",
       R"({"node_name":"store-a","relative_path":"../x"})", {}},
      {"storage policy read node", "admin", "GET", "/api/v1/training/storage/policy/store-a", "",
       {}},
      {"storage policy update node", "admin", "PUT", "/api/v1/training/storage/policy/store-a",
       R"({"reserve_gib":1,"reserve_percent":5})", {}},
      {"storage policy update bad", "admin", "PUT", "/api/v1/training/storage/policy/store-a",
       R"({"reserve_gib":-1})", {}},
      {"storage policy wrong method", "admin", "POST",
       "/api/v1/training/storage/policy/store-a", "{}", {}},
  };
  return steps;
}

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

}  // namespace

int training_routes_characterization_tests() {
  const fs::path golden = NAIM_TRAINING_ROUTES_GOLDEN_FILE;
  const fs::path root =
      fs::temp_directory_path() /
      ("naim-training-routes-" +
       naim::ComputeSha256Hex(naim::RandomTokenBase64(12)).substr(0, 12));
  fs::create_directories(root);
  json actual;
  {
    TrainingRouteRecorder recorder(root);
    recorder.Seed();
    actual = recorder.Run(TrainingRouteSteps());
  }
  std::error_code ignored;
  fs::remove_all(root, ignored);

  const char* update = std::getenv("NAIM_TRAINING_ROUTES_GOLDEN_UPDATE");
  if (update != nullptr && std::string(update) == "1") {
    std::ofstream(golden) << actual.dump(2) << '\n';
    std::cout << "training routes: golden file written (" << actual.size() << " steps)\n";
    return 0;
  }
  std::ifstream input(golden);
  Expect(input.good(), "training routes: golden file is missing: " + golden.string());
  const auto expected = json::parse(input);
  Expect(expected.size() == actual.size(), "training routes: the step count changed");
  int differences = 0;
  for (std::size_t index = 0; index < actual.size(); ++index) {
    if (expected.at(index) != actual.at(index)) {
      ++differences;
      std::cerr << "training routes: step differs\n  expected: " << expected.at(index).dump()
                << "\n  actual:   " << actual.at(index).dump() << '\n';
    }
  }
  Expect(differences == 0,
         "training routes: " + std::to_string(differences) + " steps differ from the golden file");
  std::cout << "training routes: " << actual.size() << " steps match the golden file\n";
  return 0;
}

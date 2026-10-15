#include "training/training_service.h"
#include "training/training_workflow_catalog.h"
#include <chrono>
#include <filesystem>
#include <sqlite3.h>
#include <stdexcept>

using nlohmann::json;
namespace {
void Check(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
HttpRequest Request(const std::string &method, const std::string &path,
                    const json &body = json::object()) {
  HttpRequest r;
  r.method = method;
  r.path = "/api/v1/training/" + path;
  r.body = body.dump();
  return r;
}
} // namespace
int training_workflow_tests() {
  auto root =
      std::filesystem::temp_directory_path() /
      ("naim-workflow-tests-" +
       std::to_string(
           std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root);
  const auto path = (root / "controller.sqlite").string();
  naim::ControllerStore store(path);
  store.Initialize();
  naim::controller::ControllerRequestSupport support;
  naim::controller::TrainingService service(support);
  const auto call = [&](const HttpRequest &r) {
    const auto response =
        service.HandleRequest(path, (root / "artifacts").string(), r);
    Check(response.has_value(), "workflow request not routed");
    return *response;
  };
  json graph = {{"nodes", json::array({{{"id", "model"},
                                        {"type", "model"},
                                        {"settings",
                                         {{"model_id", "base"},
                                          {"model_path", "/models/base"}}}}})},
                {"edges", json::array()}};
  Check(naim::controller::ValidateTrainingWorkflow(graph).at("ok"),
        "valid source graph rejected");
  auto bad = graph;
  bad["nodes"].push_back(bad["nodes"][0]);
  Check(!naim::controller::ValidateTrainingWorkflow(bad).at("ok").get<bool>(),
        "duplicate block accepted");
  auto create = call(Request("POST", "drafts",
                             {{"output_name", "Workflow test"},
                              {"graph", graph},
                              {"gpu_budget_hours", 1}}));
  Check(create.status_code == 201, "draft not created");
  auto draft = json::parse(create.body).at("draft");
  const auto id = draft.at("id").get<std::string>();
  draft["output_name"] = "Saved workflow";
  auto saved = call(Request("PATCH", "drafts/" + id, draft));
  Check(saved.status_code == 200, "draft update failed");
  Check(call(Request("PATCH", "drafts/" + id, draft)).status_code == 409,
        "stale draft overwrote newer version");
  draft = json::parse(saved.body).at("draft");
  auto start = call(Request("POST", "drafts/" + id + "/start",
                            {{"revision", draft.at("revision")}}));
  Check(start.status_code == 202, "workflow not launched");
  auto run = json::parse(start.body).at("run");
  const auto run_id = run.at("id").get<std::string>();
  auto again = call(Request("POST", "drafts/" + id + "/start",
                            {{"revision", draft.at("revision")}}));
  Check(json::parse(again.body).at("run").at("id") == run_id,
        "duplicate start created a different run");
  service.PumpWorkflows(path, (root / "artifacts").string());
  naim::controller::TrainingService restarted(support);
  restarted.PumpWorkflows(path, (root / "artifacts").string());
  const auto result = call(Request("GET", "runs/" + run_id + "/snapshot"));
  run = json::parse(result.body).at("run");
  Check(run.at("status") == "completed", "source block not executed");
  Check(run.at("stages")[0].at("result").at("model_path") == "/models/base",
        "source binding lost");
  int completed = 0;
  for (const auto &e : store.LoadEvents())
    if (e.category == "training" && e.event_type == "completed")
      ++completed;
  Check(completed == 1, "completed event duplicated after restart");
  // Validate type and cycle errors before any assignment can be created.
  auto catalogue = naim::controller::TrainingWorkflowCatalog();
  auto block = [&](const std::string &key, const std::string &type) {
    json settings = json::object();
    for (const auto &d : catalogue.at("blocks"))
      if (d.at("type") == type)
        for (const auto &f : d.at("fields"))
          settings[f.at("key").get<std::string>()] = f.at("default");
    return json{{"id", key}, {"type", type}, {"settings", settings}};
  };
  auto train = block("train", "train");
  train["settings"]["node_name"] = "compute";
  train["settings"]["gpu_ids"] = {"0"};
  bad = graph;
  bad["nodes"].push_back(train);
  bad["edges"].push_back(
      {{"source", "model"}, {"target", "train"}, {"targetHandle", "dataset"}});
  Check(!naim::controller::ValidateTrainingWorkflow(bad).at("ok").get<bool>(),
        "incompatible input accepted");
  // Assignment insertion is atomic and never supersedes the retained execution.
  naim::HostAssignment assignment;
  assignment.node_name = "compute";
  assignment.plane_name = "training:stable-job";
  assignment.assignment_type = "model-training-run";
  assignment.desired_generation = 1;
  assignment.desired_state_json = "{}";
  const auto first = store.EnsureHostAssignment(assignment);
  const auto second = store.EnsureHostAssignment(assignment);
  Check(first == second, "idempotent dispatch created duplicate assignment");
  Check(
      store.LoadHostAssignments("compute", std::nullopt, "training:stable-job")
              .size() == 1,
      "duplicate assignment retained");
  // Long progress reads return current work without replaying every old page.
  naim::controller::TrainingProgressStore progress(root / "progress.rocksdb");
  progress.Open();
  for (int i = 0; i < 12000; ++i)
    progress.Append("metric", {{"step", i}, {"loss", 1.0 / (i + 1)}});
  const auto tail = progress.Tail("metric", 10);
  const auto sample = progress.Sample("metric", 100);
  Check(tail.size() == 10 && tail.back().payload.at("step") == 11999,
        "latest progress is stale");
  Check(sample.front().payload.at("step") == 0 &&
            sample.back().payload.at("step") == 11999 && sample.size() <= 100,
        "full history sampling lost endpoints");
  return 0;
}

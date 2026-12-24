#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "training_route_test_client.h"

#include "naim/control/infra/controller_request_support.h"
#include "naim/control/training/training_progress_store.h"
#include "naim/control/training/training_service.h"
#include "naim/state/sqlite_store.h"

using naim::HttpRequest;
using naim::HttpResponse;

namespace fs = std::filesystem;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

fs::path MakeTempRoot(const std::string& name) {
  const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
  auto path = fs::temp_directory_path() / (name + "-" + std::to_string(now));
  fs::remove_all(path);
  fs::create_directories(path);
  return path;
}

HttpRequest JsonRequest(
    const std::string& method,
    const std::string& path,
    const json& body) {
  HttpRequest request;
  request.method = method;
  request.path = path;
  request.body = body.dump();
  request.headers["Content-Type"] = "application/json";
  return request;
}

HttpRequest GetRequest(
    const std::string& path,
    const std::map<std::string, std::string>& query_params = {}) {
  HttpRequest request;
  request.method = "GET";
  request.path = path;
  request.query_params = query_params;
  return request;
}

json Body(const HttpResponse& response) {
  return json::parse(response.body);
}

std::string FileContents(const fs::path& path) {
  std::ifstream input(path, std::ios::binary);
  Expect(input.is_open(), "training test file should be readable");
  return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

}  // namespace

int training_service_tests() {
  const fs::path root = MakeTempRoot("naim-training-service-tests");
  const fs::path db_path = root / "controller.sqlite";
  const fs::path artifacts_root = root / "artifacts";
  const fs::path model_root = root / "models" / "base-model";
  const fs::path source_root = artifacts_root / "training-dataset-sources";
  const fs::path dataset_path = source_root / "train.jsonl";
  const fs::path chat_dataset_path = source_root / "chat.jsonl";
  const fs::path docs_dataset_path = source_root / "docs.md";
  fs::create_directories(model_root);
  fs::create_directories(dataset_path.parent_path());
  {
    std::ofstream out(dataset_path);
    out << "{\"text\":\"hello\"}\n";
  }
  {
    std::ofstream out(chat_dataset_path);
    out << "{\"messages\":[{\"role\":\"user\",\"content\":\"hello\"},{\"role\":"
           "\"assistant\",\"content\":\"hi\"}]}\n";
  }
  {
    std::ofstream out(docs_dataset_path);
    out << "# Operator note\n\nNAIM training datasets can be prepared from "
           "markdown files.\n";
  }

  naim::ControllerStore store(db_path.string());
  store.Initialize();
  naim::controller::ControllerRequestSupport request_support;
  naim::controller::TrainingService service(request_support, {});
  const naim::controller::TrainingRouteTestClient client(service);

  const auto presets_response =
      client.Send(db_path.string(), artifacts_root.string(), GetRequest("/api/v1/training/presets"));
  Expect(
      presets_response.has_value() && presets_response->status_code == 200,
      "training presets should be readable");
  Expect(
      Body(*presets_response).at("presets").size() >= 4,
      "training presets should expose operator choices");

  const auto dataset_inspection_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest(
          "POST",
          "/api/v1/training/datasets/inspect",
          json{{"dataset_source", chat_dataset_path.string()}, {"dataset_format", "auto"}}));
  Expect(
      dataset_inspection_response.has_value() && dataset_inspection_response->status_code == 200,
      "training dataset inspection should be readable");
  const json dataset_inspection = Body(*dataset_inspection_response).at("inspection");
  Expect(dataset_inspection.at("ok").get<bool>() == true, "training dataset inspection should pass");
  Expect(
      dataset_inspection.at("recommended_dataset_format").get<std::string>() == "chat_messages",
      "training dataset inspection should infer chat_messages format");
  Expect(
      !dataset_inspection.at("dataset_summary").at("preview_rows").empty(),
      "training dataset inspection should expose safe preview rows");
  Expect(
      dataset_inspection.at("dataset_summary").at("quality").contains("short_rows_in_sample"),
      "training dataset inspection should expose dataset quality counters");

  const auto dataset_prepare_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest(
          "POST",
          "/api/v1/training/datasets/prepare",
          json{{"dataset_source", docs_dataset_path.string()}, {"output_name", "docs-prepared"}}));
  Expect(
      dataset_prepare_response.has_value() && dataset_prepare_response->status_code == 200,
      "training dataset preparation should be handled");
  const json dataset_preparation = Body(*dataset_prepare_response).at("preparation");
  Expect(dataset_preparation.at("ok").get<bool>() == true, "training dataset preparation should pass");
  const fs::path prepared_path =
      dataset_preparation.at("prepared_dataset").at("path").get<std::string>();
  Expect(fs::exists(prepared_path), "training dataset preparation should write normalized JSONL");
  Expect(
      dataset_preparation.at("prepared_dataset").at("format").get<std::string>() == "json",
      "training dataset preparation should produce json dataset format");

  const fs::path output_root = artifacts_root / "training-datasets";
  Expect(prepared_path == output_root / "docs-prepared" / "train.jsonl",
         "training dataset preparation should use the fixed output path");
  const auto original_rows = FileContents(prepared_path);
  const auto dataset_request = [&](const std::string& action, const json& body) {
    const auto response = client.Send(
        db_path.string(),
        artifacts_root.string(),
        JsonRequest("POST", "/api/v1/training/datasets/" + action, body));
    Expect(response.has_value(), "training dataset route should be handled");
    return *response;
  };

  const auto inspect_prepared = dataset_request(
      "inspect", {{"dataset_source", prepared_path.string()}, {"dataset_format", "json"}});
  Expect(inspect_prepared.status_code == 200 &&
             Body(inspect_prepared).at("inspection").at("ok").get<bool>(),
         "a prepared dataset should be available for controller inspection");
  const auto reimport_prepared = dataset_request(
      "prepare", {{"dataset_source", prepared_path.string()}, {"output_name", "reimport"}});
  Expect(reimport_prepared.status_code == 422 && !fs::exists(output_root / "reimport"),
         "a prepared dataset must not be used as a controller import source");

  const auto directory_source = source_root / "multiple-inputs";
  fs::create_directories(directory_source / "nested");
  std::ofstream(directory_source / "notes.md") << "First example.\n";
  std::ofstream(directory_source / "nested" / "examples.jsonl")
      << "{\"text\":\"Second example.\"}\n";
  const auto prepare_directory = dataset_request(
      "prepare",
      {{"dataset_source", directory_source.string()}, {"output_name", "directory-output"}});
  Expect(prepare_directory.status_code == 200,
         "training dataset preparation should accept an approved directory");
  const auto prepared_directory = Body(prepare_directory).at("preparation").at("prepared_dataset");
  Expect(prepared_directory.at("input_files") == 2 && prepared_directory.at("rows") == 2,
         "directory preparation should include supported nested files");

  const auto outside_file = root / "outside.jsonl";
  const std::string outside_rows = "{\"text\":\"Outside fixture.\"}\n";
  std::ofstream(outside_file) << outside_rows;
  const auto outside_prepare = dataset_request(
      "prepare", {{"dataset_source", outside_file.string()}, {"output_name", "outside"}});
  Expect(outside_prepare.status_code == 422 &&
             Body(outside_prepare).at("error").at("message").get<std::string>().find(
                 "<artifacts_root>/training-dataset-sources/") != std::string::npos &&
             !fs::exists(output_root / "outside"),
         "controller preparation must reject an outside source and show the approved input directory");
  const auto outside_inspect = dataset_request(
      "inspect", {{"dataset_source", outside_file.string()}});
  Expect(outside_inspect.status_code == 422 &&
             Body(outside_inspect).at("error").at("message").get<std::string>().find(
                 "<artifacts_root>/training-datasets/<name>/train.jsonl") != std::string::npos,
         "controller inspection must reject an outside source and show the prepared dataset path");

  Expect(dataset_request("prepare", {{"dataset_source", docs_dataset_path.string()},
                                    {"output_name", "invalid/name"}})
                 .status_code == 422 &&
             !fs::exists(output_root / "invalid"),
         "training dataset preparation must reject a multi-component output name");

  for (const auto& name : json::array({"", "a b", "..", std::string(129, 'a'), 12})) {
    Expect(dataset_request("prepare", {{"dataset_source", docs_dataset_path.string()},
                                       {"output_name", name}}).status_code == 422,
           "dataset preparation must reject invalid output names");
  }
  const auto automatic = dataset_request("prepare", {{"dataset_source", docs_dataset_path.string()}});
  Expect(automatic.status_code == 200 && Body(automatic).at("preparation").at("ok").get<bool>(),
         "dataset preparation should generate an output name when omitted");

  const auto empty_source = source_root / "empty.jsonl";
  std::ofstream(empty_source).close();
  const auto empty_preparation = dataset_request(
      "prepare", {{"dataset_source", empty_source.string()}, {"output_name", "docs-prepared"}});
  Expect(empty_preparation.status_code == 422 ||
             (empty_preparation.status_code == 200 &&
              !Body(empty_preparation).at("preparation").at("ok").get<bool>()),
         "preparation with no valid rows should fail");
  Expect(FileContents(prepared_path) == original_rows,
         "failed preparation must preserve the previous dataset bytes");

#if !defined(_WIN32)
  const auto source_link = source_root / "linked.jsonl";
  fs::create_symlink(outside_file, source_link);
  Expect(dataset_request("prepare", {{"dataset_source", source_link.string()},
                                    {"output_name", "source-link"}})
                 .status_code == 422 &&
             !fs::exists(output_root / "source-link"),
         "training dataset preparation must reject a source symbolic link");
  Expect(dataset_request("inspect", {{"dataset_source", source_link.string()}}).status_code == 422,
         "controller inspection must reject a source symbolic link");

  const auto linked_directory = source_root / "directory-with-link";
  fs::create_directories(linked_directory / "nested");
  fs::create_symlink(outside_file, linked_directory / "nested" / "sample.jsonl");
  const auto prepare_linked_directory = dataset_request(
      "prepare", {{"dataset_source", linked_directory.string()}, {"output_name", "nested-link"}});
  Expect(prepare_linked_directory.status_code == 422 ||
             (prepare_linked_directory.status_code == 200 &&
              !Body(prepare_linked_directory).at("preparation").at("ok").get<bool>()),
         "preparation must not read a symbolic link inside an input directory");
  Expect(!fs::exists(output_root / "nested-link" / "train.jsonl"),
         "a nested source link must not produce a training file");

  fs::create_directory_symlink(root, output_root / "linked-parent");
  Expect(dataset_request("prepare", {{"dataset_source", docs_dataset_path.string()},
                                     {"output_name", "linked-parent"}}).status_code == 422 &&
             !fs::exists(root / "train.jsonl"),
         "dataset preparation must reject a linked output directory");

  const auto linked_output = output_root / "linked-output" / "train.jsonl";
  fs::create_directories(linked_output.parent_path());
  fs::create_symlink(outside_file, linked_output);
  Expect(dataset_request("prepare", {{"dataset_source", docs_dataset_path.string()},
                                    {"output_name", "linked-output"}})
                 .status_code == 422 &&
             fs::is_symlink(linked_output) && FileContents(outside_file) == outside_rows,
         "training dataset preparation must leave a linked output and its target intact");
#endif

  const auto missing_preflight_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest("POST", "/api/v1/training/preflight", json::object()));
  Expect(
      missing_preflight_response.has_value() && missing_preflight_response->status_code == 200,
      "training preflight should return validation payload");
  Expect(
      Body(*missing_preflight_response).at("preflight").at("ok").get<bool>() == false,
      "training preflight should reject missing required fields");

  const auto valid_preflight_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest(
          "POST",
          "/api/v1/training/preflight",
          json{{"method", "sft_lora"},
               {"runner_profile", "hf-trl-sft"},
               {"base_model_path", model_root.string()},
               {"dataset_source", dataset_path.string()},
               {"dataset_format", "json"},
               {"node_profile", json{{"node_name", "train-node-a"}, {"total_gpu_vram_mb", 12000}, {"free_gpu_vram_mb", 9000}}},
               {"training_config", json{{"dataset_text_field", "text"}, {"max_seq_length", 64}}}}));
  Expect(
      valid_preflight_response.has_value() && valid_preflight_response->status_code == 200,
      "valid training preflight should work");
  const json valid_preflight = Body(*valid_preflight_response).at("preflight");
  Expect(valid_preflight.at("ok").get<bool>() == true, "valid training preflight should pass");
  Expect(
      valid_preflight.at("dataset_summary").at("total_rows").get<std::uint64_t>() == 1,
      "valid training preflight should summarize local dataset rows");
  Expect(
      valid_preflight.at("recommended_training_config").at("max_seq_length").get<int>() == 64,
      "valid training preflight should preserve explicit max_seq_length");
  Expect(
      valid_preflight.at("recommended_training_config").contains("gradient_accumulation_steps"),
      "valid training preflight should recommend missing runtime parameters");
  Expect(
      valid_preflight.at("fit_profile").at("memory_class").get<std::string>() == "low",
      "valid training preflight should classify node fit from node_profile");
  Expect(
      valid_preflight.at("fit_profile").at("recommended_method").get<std::string>() == "sft_qlora",
      "valid training preflight should recommend qlora for constrained vram");
  Expect(
      !valid_preflight.at("recommendation_notes").empty(),
      "valid training preflight should explain recommendations");
  Expect(
      std::any_of(
          valid_preflight.at("checks").begin(),
          valid_preflight.at("checks").end(),
          [](const json& check) {
            return check.value("code", std::string{}) == "node_name" &&
                   check.value("severity", std::string{}) == "warning";
          }),
      "valid preflight without node should warn that assignment will not run "
      "automatically");

  const auto preflight_for_dataset = [&](const fs::path& source) {
    const auto response = client.Send(
        db_path.string(),
        artifacts_root.string(),
        JsonRequest("POST", "/api/v1/training/preflight",
                    {{"method", "sft_lora"},
                     {"runner_profile", "hf-trl-sft"},
                     {"base_model_path", model_root.string()},
                     {"dataset_source", source.string()},
                     {"dataset_format", "json"},
                     {"node_name", "train-node-a"}}));
    Expect(response.has_value() && response->status_code == 200,
           "preflight should return validation payload");
    return Body(*response).at("preflight");
  };
  const auto remote_preflight = preflight_for_dataset(outside_file);
  const auto& remote_summary = remote_preflight.at("dataset_summary");
  Expect(remote_preflight.at("ok").get<bool>() &&
             remote_summary.at("reason") == "path_policy" &&
             !remote_summary.at("available").get<bool>() &&
             !remote_summary.contains("preview_rows") && !remote_summary.contains("total_rows"),
         "preflight must defer a source outside its approved directories without failing the job");
  const auto& remote_checks = remote_preflight.at("checks");
  Expect(std::any_of(remote_checks.begin(), remote_checks.end(), [](const json& check) {
           return check.at("code") == "dataset_path_policy" &&
                  check.at("severity") == "warning" &&
                  check.at("message").get<std::string>().find("node_name") != std::string::npos;
         }),
         "preflight must warn when it skips the sample and explain how to inspect on a node");

  const auto unavailable_preflight =
      preflight_for_dataset(source_root / "missing.jsonl");
  const auto& unavailable_checks = unavailable_preflight.at("checks");
  Expect(unavailable_preflight.at("dataset_summary").at("reason") == "not_local" &&
             std::any_of(unavailable_checks.begin(), unavailable_checks.end(), [](const json& check) {
               return check.at("code") == "dataset_not_local" &&
                      check.at("severity") == "info";
             }),
         "preflight must distinguish an unavailable approved path from a policy refusal");

  const auto missing_model_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest(
          "POST",
          "/api/v1/training/jobs",
          json{{"dataset_source", dataset_path.string()}, {"node_name", "train-node-a"}}));
  Expect(
      missing_model_response.has_value() && missing_model_response->status_code == 422,
      "training create should reject missing base model");

  const auto invalid_runner_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest(
          "POST",
          "/api/v1/training/jobs",
          json{{"runner_profile", "unknown-runner"},
               {"base_model_path", model_root.string()},
               {"dataset_source", dataset_path.string()}}));
  Expect(
      invalid_runner_response.has_value() && invalid_runner_response->status_code == 422,
      "training create should reject unsupported runner");

  const auto invalid_method_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest(
          "POST",
          "/api/v1/training/jobs",
          json{{"method", "full_finetune"},
               {"base_model_path", model_root.string()},
               {"dataset_source", dataset_path.string()}}));
  Expect(
      invalid_method_response.has_value() && invalid_method_response->status_code == 422,
      "training create should reject unsupported method");

  const auto create_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest(
          "POST",
          "/api/v1/training/jobs",
          json{
              {"method", "sft_lora"},
              {"runner_profile", "hf-trl-sft"},
              {"model_id", "local-test-model"},
              {"base_model_path", model_root.string()},
              {"dataset_source", dataset_path.string()},
              {"dataset_format", "json"},
              {"node_name", "train-node-a"},
                      {"output_root", (root / "node-output").string()},
              {"training_config", json{{"dry_run", true}, {"max_seq_length", 256},
                                       {"controller_workflow_inputs", true}}},
          }));
  Expect(create_response.has_value(), "create training response should be handled");
  Expect(create_response->status_code == 202, "training job create should be accepted");
  const json create_body = Body(*create_response);
  const std::string job_id = create_body.at("job").at("id").get<std::string>();
  const auto stored_job = store.LoadModelTrainingJob(job_id);
  Expect(stored_job.has_value(), "training job should be persisted");
  Expect(!json::parse(stored_job->training_config_json).contains("controller_workflow_inputs"),
         "a direct request cannot authorize remote workflow inputs");
  Expect(stored_job->status == "queued", "training job should start queued");
  Expect(fs::exists(stored_job->progress_store_path), "training progress RocksDB should exist");

  const auto assignments = store.LoadHostAssignments(
      std::make_optional<std::string>("train-node-a"),
      naim::HostAssignmentStatus::Pending);
  Expect(
      std::any_of(
          assignments.begin(),
          assignments.end(),
          [&](const naim::HostAssignment& assignment) {
            return assignment.assignment_type == "model-training-run" &&
                   assignment.desired_state_json.find(job_id) != std::string::npos;
          }),
      "training job should enqueue model-training-run assignment");

  const auto training_assignment = std::find_if(assignments.begin(), assignments.end(),
      [&](const auto& assignment) {
        return assignment.assignment_type == "model-training-run" &&
               assignment.desired_state_json.find(job_id) != std::string::npos;
      });
  const json archive_progress{{"phase", "verifying-input-archive"},
                              {"bytes_done", 8589934592ULL}, {"bytes_total", 17179869184ULL}};
  store.UpdateHostAssignmentStatus(training_assignment->id, naim::HostAssignmentStatus::Claimed,
                                  "worker accepted input verification");
  Expect(store.UpdateHostAssignmentProgress(training_assignment->id, archive_progress.dump()),
         "a claimed input check must accept progress");
  const auto preparing_job = client.Send(db_path.string(), artifacts_root.string(),
      GetRequest("/api/v1/training/jobs/" + job_id));
  Expect(preparing_job && Body(*preparing_job).at("job").at("assignment_progress") == archive_progress,
         "job details must expose live archive progress before runtime metrics exist");

  {
    naim::controller::TrainingProgressStore progress_store(stored_job->progress_store_path);
    progress_store.Open();
    progress_store.Append("metric", json{{"step", 1}, {"loss", 0.25}, {"progress_percent", 25}});
    progress_store.Append("metric", json{{"step", 2}, {"loss", 0.12}, {"progress_percent", 50}, {"ts", 1792260000}});
    progress_store.Append("log", json{{"level", "info"}, {"message", "started"}});
  }

  const auto list_response =
      client.Send(db_path.string(), artifacts_root.string(), GetRequest("/api/v1/training/jobs"));
  Expect(list_response.has_value() && list_response->status_code == 200,
         "training job list should work");
  Expect(Body(*list_response).at("jobs").size() == 1, "training job list should include one job");
  auto summary_request = GetRequest("/api/v1/training/jobs");
  summary_request.query_params["view"] = "summary";
  const auto summary_response = client.Send(db_path.string(), artifacts_root.string(), summary_request);
  Expect(summary_response && summary_response->status_code == 200,
         "compact job history should load");
  const auto compact_job = Body(*summary_response).at("jobs")[0];
  const auto full_job = Body(*list_response).at("jobs")[0];
  Expect(compact_job.at("id") == full_job.at("id") &&
             compact_job.at("status") == full_job.at("status") &&
             !compact_job.contains("base_model_path") &&
             compact_job.dump().size() < full_job.dump().size(),
         "job summaries changed status or retained full execution settings");


  const auto metrics_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      GetRequest("/api/v1/training/jobs/" + job_id + "/metrics"));
  Expect(metrics_response.has_value() && metrics_response->status_code == 200,
         "training metrics should be readable");
  Expect(Body(*metrics_response).at("events").size() == 2,
         "training metrics should include appended metrics");
  const auto measured_events = Body(*metrics_response).at("events");
  Expect(measured_events.at(0).at("payload").at("ts").get<std::int64_t>() > 0,
         "progress without a source time must receive a controller receipt time");
  Expect(measured_events.at(1).at("payload").at("ts") == 1792260000,
         "the source progress time must stay unchanged");

  const auto paged_metrics_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      GetRequest(
          "/api/v1/training/jobs/" + job_id + "/metrics",
          {{"after", "1"}, {"limit", "1"}}));
  Expect(
      paged_metrics_response.has_value() && paged_metrics_response->status_code == 200,
      "training metrics cursor read should work");
  Expect(
      Body(*paged_metrics_response).at("events").size() == 1,
      "training metrics cursor read should respect limit");

  const auto stop_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest("POST", "/api/v1/training/jobs/" + job_id + "/stop", json::object()));
  Expect(stop_response.has_value() && stop_response->status_code == 200,
         "training stop should update status");
  Expect(Body(*stop_response).at("job").at("status").get<std::string>() == "stopping",
         "training stop should set stopping status");

  auto stopped_job = store.LoadModelTrainingJob(job_id).value();
  stopped_job.status = "stopped";
  stopped_job.phase = "stopped";
  stopped_job.error_message = "previous attempt error";
  store.UpsertModelTrainingJob(stopped_job);
  Expect(client.Send(db_path.string(), artifacts_root.string(),
      JsonRequest("POST", "/api/v1/training/jobs/" + job_id + "/resume", json::object()))->status_code == 409,
      "metadata-only stop must not permit duplicate compute");
  for (const auto& assignment : store.LoadHostAssignments(stopped_job.node_name, std::nullopt, "training:" + job_id))
    if (assignment.assignment_type == "model-training-run") store.UpdateHostAssignmentStatus(assignment.id, naim::HostAssignmentStatus::Applied, "worker acknowledged stop");
  const auto resume_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest("POST", "/api/v1/training/jobs/" + job_id + "/resume", json::object()));
  Expect(resume_response.has_value() && resume_response->status_code == 200,
         "training resume should update status");
  Expect(Body(*resume_response).at("job").at("status").get<std::string>() == "queued",
         "training resume should set queued status");
  Expect(Body(*resume_response).at("job").at("error_message").get<std::string>().empty(),
         "training resume should clear the previous error");

  const auto hide_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest("POST", "/api/v1/training/jobs/" + job_id + "/hide", json::object()));
  Expect(
      hide_response.has_value() && hide_response->status_code == 200,
      "training hide should work");
  const auto hidden_list_response =
      client.Send(db_path.string(), artifacts_root.string(), GetRequest("/api/v1/training/jobs"));
  Expect(
      hidden_list_response.has_value() && hidden_list_response->status_code == 200,
      "training list after hide should work");
  Expect(
      Body(*hidden_list_response).at("jobs").empty(),
      "hidden training jobs should be excluded from list");
  const auto hidden_get_response = client.Send(
      db_path.string(), artifacts_root.string(), GetRequest("/api/v1/training/jobs/" + job_id));
  Expect(
      hidden_get_response.has_value() && hidden_get_response->status_code == 200,
      "hidden training job should remain readable by id");

  stopped_job = store.LoadModelTrainingJob(job_id).value();
  stopped_job.status = "stopped";
  store.UpsertModelTrainingJob(stopped_job);
  const auto delete_response = client.Send(
      db_path.string(),
      artifacts_root.string(),
      JsonRequest("DELETE", "/api/v1/training/jobs/" + job_id, json::object()));
  Expect(delete_response.has_value() && delete_response->status_code == 200,
         "training delete should remove metadata");

  // A prepared dataset is a stage, not a completed end-to-end experiment.
  const auto invoke = [&](const std::string &method, const std::string &path,
                          const json &body = json::object()) {
    return client
        .Send(db_path.string(), artifacts_root.string(),
                       JsonRequest(method, "/api/v1/training/" + path, body))
        .value();
  };
  naim::ModelTrainingJobRecord prepared;
  prepared.id = "prepared-source";
  prepared.status = prepared.phase = "completed";
  prepared.created_at = prepared.updated_at = "2026-10-15 10:00:00";
  store.UpsertModelTrainingJob(prepared);
  const auto plan =
      json{{"id", "full-cycle"},
           {"output_name", "Full speech cycle"},
           {"stages", json::array({json{{"key", "data"},
                                        {"label", "Prepare data"},
                                        {"job_ids", {prepared.id}}},
                                   json{{"key", "reader"},
                                        {"label", "Train reader"},
                                        {"job_ids", {"reader-stage"}},
                                        {"confirmation_required", true}},
                                   json{{"key", "validation"},
                                        {"label", "Device validation"},
                                        {"manual", true}}})}};
  auto response = invoke("POST", "runs", plan);
  Expect(response.status_code == 201, "run creation should succeed");
  auto run = Body(response).at("run");
  Expect(run.at("status") == "queued" && run.at("completed_stages") == 1 &&
             run.at("total_stages") == 3,
         "completed data must not complete the planned cycle");
  Expect(invoke("POST", "runs", plan).status_code == 409,
         "run creation must not replace an existing plan");
  auto duplicate_plan = plan;
  duplicate_plan["id"] = "duplicate-owner";
  Expect(invoke("POST", "runs", duplicate_plan).status_code == 409,
         "job ownership must be unique");
  auto malformed = plan;
  malformed["id"] = "bad-plan";
  malformed["stages"][0]["job_ids"] = json::array();
  malformed["stages"][1]["key"] = "data";
  Expect(invoke("POST", "runs", malformed).status_code == 422,
         "stage keys must be unique");
  auto history = Body(invoke("GET", "runs")).at("runs");
  Expect(history.size() == 1 && history[0].at("id") == "full-cycle",
         "history must contain one parent, without member duplicates");
  auto cycle_summary_request = GetRequest("/api/v1/training/runs");
  cycle_summary_request.query_params["view"] = "summary";
  const auto cycle_summary_response = client.Send(db_path.string(), artifacts_root.string(), cycle_summary_request);
  Expect(cycle_summary_response && cycle_summary_response->status_code == 200,
         "compact cycle history should load");
  const auto compact_run = Body(*cycle_summary_response).at("runs")[0];
  const auto projected_records = store.LoadModelTrainingRunSummaries();
  Expect(projected_records.size() == 1, "run summary projection lost a run");
  const auto projected = json::parse(projected_records.front().payload_json);
  Expect(
      projected.at("stages").at(1).at("confirmation_required").is_boolean() &&
          projected.at("stages").at(1).at("job_ids") ==
              json::array({"reader-stage"}) &&
          !projected.contains("graph") && !projected.contains("executors") &&
          !projected.at("stages").at(0).contains("result"),
      "History projection lost typed control fields or retained execution "
      "payloads");
  Expect(compact_run.at("id") == "full-cycle" &&
             compact_run.at("completed_stages") == history[0].at("completed_stages") &&
             compact_run.at("total_stages") == history[0].at("total_stages") &&
             !compact_run.contains("stages"),
         "run summaries lost progress or retained stage execution data");

  Expect(Body(invoke("GET", "jobs")).at("jobs").size() == 1,
         "source catalogues must retain stage jobs");
  Expect(invoke("DELETE", "jobs/prepared-source").status_code == 409,
         "member metadata cannot be deleted independently");
  Expect(invoke("POST", "runs/full-cycle/stop").status_code == 200,
         "run can stop between stages");
  auto child = json{{"id", "reader-stage"},
                    {"method", "ctc_head"},
                    {"runner_profile", "hf-audio-ctc"},
                    {"dataset_format", "speech_jsonl"},
                    {"base_model_path", model_root.string()},
                    {"dataset_source", dataset_path.string()},
                    {"node_name", "buildhost"},
                    {"output_root", "/storage/reader-stage"},
                    {"training_config", {{"gpu_ids", {0, 3}}}}};
  Expect(invoke("POST", "jobs", child).status_code == 409,
         "stopped parent must block future job submission");
  // New service/store instances read the persisted stop latch.
  naim::controller::TrainingService restarted(request_support, {});
  auto durable =
      naim::controller::TrainingRouteTestClient(restarted).Send(db_path.string(), artifacts_root.string(),
                              GetRequest("/api/v1/training/runs/full-cycle"));
  Expect(Body(*durable).at("run").at("status") == "stopped",
         "run control must survive a controller restart");
  Expect(invoke("POST", "runs/full-cycle/resume").status_code == 200,
         "parent can resume before the next stage exists");
  Expect(invoke("POST", "jobs", child).status_code == 202,
         "resumed parent allows its planned stage");
  Expect(Body(invoke("GET", "runs/full-cycle")).at("run").at("status") ==
             "running",
         "active stage drives overall status");
  Expect(invoke("PATCH", "runs/full-cycle/stages/reader",
                {{"status", "completed"}})
                 .status_code == 409,
         "a running stage cannot be confirmed");
  Expect(invoke("POST", "runs/full-cycle/stop").status_code == 200,
         "stop must reach the active stage");
  Expect(store.LoadModelTrainingJob("reader-stage")->status == "stopping",
         "parent stop must stop its owned child");
  auto reader_stage = store.LoadModelTrainingJob("reader-stage").value();
  reader_stage.status = reader_stage.phase = "stopped";
  store.UpsertModelTrainingJob(reader_stage);
  Expect(invoke("POST", "jobs/reader-stage/resume").status_code == 409,
         "direct child resume cannot bypass the parent latch");
  for (const auto& assignment : store.LoadHostAssignments("buildhost", std::nullopt, "training:reader-stage"))
    if (assignment.assignment_type == "model-training-run") store.UpdateHostAssignmentStatus(assignment.id, naim::HostAssignmentStatus::Applied, "worker acknowledged stop");
  Expect(invoke("POST", "runs/full-cycle/resume").status_code == 200,
         "parent resume should queue only unfinished work");
  Expect(store.LoadModelTrainingJob("prepared-source")->status == "completed",
         "resume must retain completed data");
  reader_stage = store.LoadModelTrainingJob("reader-stage").value();
  reader_stage.status = reader_stage.phase = "stopped";
  store.UpsertModelTrainingJob(reader_stage);
  Expect(invoke("PATCH", "runs/full-cycle/stages/reader",
                {{"status", "completed"}})
                 .status_code == 200,
         "coordinator may accept a bounded training stop after checks");
  run = Body(invoke("GET", "runs/full-cycle")).at("run");
  Expect(run.at("status") == "queued" && run.at("completed_stages") == 2,
         "device checks keep the cycle open");
  Expect(invoke("PATCH", "runs/full-cycle/stages/validation", {{"status", "running"}}).status_code == 200,
         "external validation can report active work");
  auto stopping_external = invoke("POST", "runs/full-cycle/stop");
  Expect(Body(stopping_external).at("run").at("status") == "stopping",
         "external work stays active until its executor confirms stop");
  Expect(invoke("PATCH", "runs/full-cycle/stages/validation", {{"status", "stopped"}}).status_code == 200,
         "external executor can acknowledge stop");
  Expect(Body(invoke("GET", "runs/full-cycle")).at("run").at("status") == "stopped",
         "acknowledged external stop stops the run");
  Expect(invoke("POST", "runs/full-cycle/resume").status_code == 200,
         "external validation can resume from its pending state");
  Expect(invoke("POST", "runs/full-cycle/fail",
                {{"message", "Device validation failed"}})
                 .status_code == 200,
         "coordinator failure must be recorded");
  Expect(Body(invoke("GET", "runs/full-cycle")).at("run").at("status") ==
             "failed",
         "coordinator errors must not look queued");
  Expect(invoke("POST", "runs/full-cycle/resume").status_code == 200,
         "coordinator failure can resume");
  Expect(invoke("PATCH", "runs/full-cycle/stages/validation",
                {{"status", "completed"}, {"result", {{"passed", true}}}})
                 .status_code == 200,
         "manual validation can record its result");
  Expect(Body(invoke("GET", "runs/full-cycle")).at("run").at("status") ==
             "completed",
         "only all completed stages complete the cycle");
  Expect(invoke("POST", "runs/full-cycle/hide").status_code == 200,
         "completed parent can be hidden");
  Expect(Body(invoke("GET", "runs")).at("runs").empty(),
         "hidden parents must not expose orphan child entries");
  Expect(store.LoadModelTrainingJob("prepared-source").has_value(),
         "hiding must retain all artifacts and execution records");

  json phase_run = {{"id", "phase-order"}, {"control", "running"},
                    {"updated_at", "2026-10-23 00:00:00"},
                    {"stages", json::array({
                         {{"key", "current"}, {"label", "Current calibration"},
                          {"job_ids", json::array()}, {"manual_status", "running"}},
                         {{"key", "next"}, {"label", "Next calibration"},
                          {"job_ids", json::array()}, {"manual_status", "pending"},
                          {"recovery_pending", true}},
                         {{"key", "later"}, {"label", "Later calibration"},
                          {"job_ids", json::array()}, {"manual_status", "pending"},
                          {"recovery_pending", true}},
                         {{"key", "budget"}, {"label", "Budget wait"},
                          {"job_ids", json::array()}, {"manual_status", "pending"},
                          {"budget_wait", json::object()}}})}};
  store.UpsertModelTrainingRun({"phase-order", phase_run.dump()});
  Expect(Body(invoke("GET", "runs/phase-order")).at("run").at("phase") ==
             "Current calibration",
         "future queued work or budget waits must not replace the active phase");
  phase_run["stages"][0]["manual_status"] = "completed";
  store.UpsertModelTrainingRun({"phase-order", phase_run.dump()});
  Expect(Body(invoke("GET", "runs/phase-order")).at("run").at("phase") ==
             "Next calibration",
         "the first queued stage should describe work when no stage runs");

  fs::remove_all(root);
  std::cout << "ok: training-service\n";
  return 0;
}

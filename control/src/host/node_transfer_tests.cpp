#include <iostream>
#include <stdexcept>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/host/model_file_requests.h"
#include "naim/control/host/node_link_address.h"
#include "naim/control/host/node_peer_links.h"
#include "naim/control/host/node_transfer_tickets.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/training/training_artifacts.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

using naim::controller::ControllerTimeSupport;
using naim::controller::ModelFileRequests;
using naim::controller::NodeLinkAddress;
using naim::controller::NodePeerLinks;
using naim::controller::NodeTransferTickets;
using naim::controller::ServiceOutcome;
using naim::controller::ServiceResult;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

void ExpectStatus(const ServiceResult& result, ServiceOutcome outcome, const std::string& status) {
  Expect(result.outcome == outcome && result.payload.value("status", std::string{}) == status,
         "expected " + status + ", got " + result.payload.dump());
}

void AddNode(naim::ControllerStore& store, const std::string& name, const std::string& role) {
  naim::RegisteredHostRecord host;
  host.node_name = name;
  host.registration_state = "registered";
  host.session_state = "connected";
  host.session_expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.derived_role = role;
  host.capabilities_json = json{{"storage_root", "/srv/naim"}}.dump();
  store.UpsertRegisteredHost(host);
}

void AddLink(naim::ControllerStore& store, const std::string& node, const std::string& peer) {
  naim::HostPeerLinkRecord link;
  link.observer_node_name = node;
  link.peer_node_name = peer;
  link.peer_endpoint = "http://" + peer + ":29997";
  link.tcp_reachable = true;
  link.last_seen_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  link.last_probe_at = link.last_seen_at;
  store.UpsertHostPeerLink(link);
}

void TestPeerLinks(naim::ControllerStore& store) {
  const NodePeerLinks links(store);
  AddLink(store, "worker", "storage");
  Expect(!links.DirectEndpoint("worker", "storage").has_value() &&
             links.BuildPayload("worker").at("summary").at("partial") == 1,
         "a link that only one node sees is direct");
  AddLink(store, "storage", "worker");
  Expect(links.DirectEndpoint("worker", "storage") == "http://storage:29997",
         "two nodes that see each other have no direct link");
  const auto all = links.BuildPayload(std::nullopt);
  Expect(all.at("summary").at("direct") == 2 && all.at("node_name").is_null(),
         "wrong summary: " + all.dump());
}

int ClaimRead(naim::ControllerStore& store, const std::string& plane, const std::string& type,
              const json& data, const std::string& node = "worker") {
  naim::HostAssignment assignment;
  assignment.node_name = node;
  assignment.plane_name = plane;
  assignment.desired_generation = 1;
  assignment.assignment_type = type;
  assignment.desired_state_json = data.dump();
  store.EnqueueHostAssignments({assignment});
  const auto claimed = store.ClaimNextHostAssignment(node);
  Expect(claimed && claimed->plane_name == plane, "claim read fixture");
  return claimed->id;
}

void TestTickets(const std::string& db_path, naim::ControllerStore& store) {
  const NodeTransferTickets tickets(db_path, store);
  const json read_model{{"source_node_name", "storage"}, {"local_path", "/srv/naim/models/a.gguf"}};
  const json data{{"bootstrap_model", read_model}};
  json request{{"source_node_name", "storage"}, {"source_paths", {"models/a.gguf"}}};
  ExpectStatus(tickets.IssueFiles("worker", request), ServiceOutcome::Ok, "denied");
  const auto reader = ClaimRead(store, "bootstrap", "apply-node-state", data);
  request["requester_assignment_id"] = reader;
  auto mixed = request;
  mixed["source_paths"].push_back("models/b.gguf");
  ExpectStatus(tickets.IssueFiles("worker", mixed), ServiceOutcome::Ok, "denied");
  const auto issued = tickets.IssueFiles("worker", request);
  ExpectStatus(issued, ServiceOutcome::Ok, "issued");
  Expect(issued.payload.at("source_paths") == json{"/srv/naim/models/a.gguf"},
         "the path is not in the storage folder");
  const json ticket{{"ticket_id", issued.payload.at("ticket_id")}};
  const auto checked_download = tickets.CheckDownload("storage", ticket);
  ExpectStatus(checked_download, ServiceOutcome::Ok, "valid");
  Expect(checked_download.payload.at("cache_seconds") == 2, "fresh download approval window");
  ExpectStatus(tickets.CheckDownload("worker", ticket), ServiceOutcome::Ok, "denied");
  for (const char* path : {"../a", "/etc/passwd", "models//a", "", "models\\a"}) {
    ExpectStatus(tickets.IssueFiles(
                     "worker", {{"source_node_name", "storage"}, {"source_paths", {path}}}),
                 ServiceOutcome::InvalidRequest, "bad_request");
  }
  ExpectStatus(tickets.IssueFiles("compute", {{"requester_node_name", "worker"},
                                              {"source_node_name", "storage"},
                                              {"source_paths", {"models/a.gguf"}}}),
               ServiceOutcome::InvalidRequest, "bad_request");
  ExpectStatus(tickets.IssueFiles("compute", request), ServiceOutcome::Ok, "denied");
  request["requester_assignment_id"] =
      ClaimRead(store, "offline", "apply-node-state", data, "compute");
  ExpectStatus(tickets.IssueFiles("compute", request), ServiceOutcome::Ok, "not_available");
  store.UpdateHostAssignmentStatus(reader, naim::HostAssignmentStatus::Failed);
  ExpectStatus(tickets.CheckDownload("storage", ticket), ServiceOutcome::Ok, "denied");
  Expect(store.RetryFailedHostAssignment(reader), "retry read");
  Expect(store.ClaimNextHostAssignment("worker").has_value(), "claim retry read");
  ExpectStatus(tickets.CheckDownload("storage", ticket), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(reader, naim::HostAssignmentStatus::Applied);

  json upload{{"target_node_name", "storage"},
              {"target_relative_path", "prepared/example/base/b.gguf"},
              {"sha256", std::string(64, 'a')},
              {"size_bytes", 7}};
  const auto denied = [&](const json& body) {
    ExpectStatus(tickets.IssueUpload("worker", body), ServiceOutcome::Ok, "denied");
  };
  ExpectStatus(tickets.IssueUpload("worker", upload), ServiceOutcome::InvalidRequest,
               "bad_request");
  naim::HostAssignment assignment;
  assignment.node_name = "worker";
  assignment.plane_name = "example";
  assignment.desired_generation = 1;
  assignment.assignment_type = "apply-node-state";
  json model{{"model_id", "example"}, {"target_filename", "b.gguf"},
             {"source_node_name", "storage"}, {"writeback", {{"enabled", true}}}};
  assignment.desired_state_json = json{{"bootstrap_model", model}}.dump();
  upload["assignment_id"] = store.EnsureHostAssignment(assignment);
  denied(upload);
  const auto claim = store.ClaimNextHostAssignment("worker");
  Expect(claim.has_value(), "expected a claimed model assignment");
  upload["assignment_id"] = claim->id;
  auto wrong = upload;
  wrong["assignment_id"] = claim->id + 1;
  denied(wrong);
  wrong = upload;
  wrong["target_node_name"] = "compute";
  denied(wrong);
  wrong = upload;
  wrong["target_relative_path"] = "prepared/example/base/c.gguf";
  denied(wrong);
  wrong = upload;
  wrong["if_missing"] = false;
  denied(wrong);
  ExpectStatus(tickets.IssueUpload("compute", upload), ServiceOutcome::Ok, "denied");
  const auto target = tickets.IssueUpload("worker", upload);
  ExpectStatus(target, ServiceOutcome::Ok, "issued");
  const json upload_ticket{{"ticket_id", target.payload.at("ticket_id")}};
  const auto checked_upload = tickets.CheckUpload("storage", upload_ticket);
  ExpectStatus(checked_upload, ServiceOutcome::Ok, "valid");
  Expect(checked_upload.payload.at("cache_seconds") == 2, "fresh upload approval window");
  ExpectStatus(tickets.CheckUpload("worker", upload_ticket), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(claim->id, naim::HostAssignmentStatus::Failed);
  ExpectStatus(tickets.CheckUpload("storage", upload_ticket), ServiceOutcome::Ok, "denied");
  Expect(store.RetryFailedHostAssignment(claim->id), "retry model assignment");
  Expect(store.ClaimNextHostAssignment("worker").has_value(), "claim retry");
  ExpectStatus(tickets.CheckUpload("storage", upload_ticket), ServiceOutcome::Ok, "denied");
  ExpectStatus(tickets.IssueUpload("worker", upload), ServiceOutcome::Ok, "issued");
  store.UpdateHostAssignmentStatus(claim->id, naim::HostAssignmentStatus::Applied);

  assignment.desired_generation++;
  model["writeback"]["if_missing"] = false;
  assignment.desired_state_json = json{{"bootstrap_model", model}}.dump();
  store.EnqueueHostAssignments({assignment});
  const auto writeback = store.ClaimNextHostAssignment("worker");
  Expect(writeback.has_value(), "claim explicit model replacement");
  wrong["assignment_id"] = writeback->id;
  ExpectStatus(tickets.IssueUpload("worker", wrong), ServiceOutcome::Ok, "issued");
  store.UpdateHostAssignmentStatus(writeback->id, naim::HostAssignmentStatus::Applied);

  assignment.assignment_type = "model-training-run";
  assignment.plane_name = "training:example";
  const json publication{{"node_name", "storage"}, {"format", "files-v2"},
                         {"relative_root", "training/jobs"}};
  assignment.desired_state_json = json{{"job_id", "example"},
      {"training_config", {{"storage_publication", publication}}}}.dump();
  store.EnqueueHostAssignments({assignment});
  const auto run = store.ClaimNextHostAssignment("worker");
  Expect(run.has_value(), "claim training publication");
  upload["assignment_id"] = run->id;
  denied(upload);
  assignment.plane_name = "training:parallel";
  auto other = json::parse(assignment.desired_state_json);
  other["job_id"] = "parallel";
  assignment.desired_state_json = other.dump();
  store.EnqueueHostAssignments({assignment});
  const auto parallel = store.ClaimNextHostAssignment("worker");
  Expect(parallel.has_value(), "claim concurrent training publication");
  auto batch = upload;
  batch["target_relative_path"] = "training/artifacts";
  batch["purpose"] = "batch-v1";
  const auto first_batch = tickets.IssueUpload("worker", batch);
  ExpectStatus(first_batch, ServiceOutcome::Ok, "issued");
  store.UpdateHostAssignmentStatus(parallel->id, naim::HostAssignmentStatus::Applied);
  ExpectStatus(tickets.CheckUpload("storage", {{"ticket_id", first_batch.payload.at("ticket_id")}}),
               ServiceOutcome::Ok, "valid");
  batch["if_missing"] = false;
  denied(batch);
  upload["target_relative_path"] = "training/artifacts/manifests/" +
                                   std::string(64, 'a') + ".json";
  ExpectStatus(tickets.IssueUpload("worker", upload), ServiceOutcome::Ok, "issued");
  upload["sha256"] = std::string(64, 'b');
  denied(upload);
  store.UpdateHostAssignmentStatus(run->id, naim::HostAssignmentStatus::Applied);
  assignment.assignment_type = "model-training-workspace-release";
  assignment.plane_name = "release:example";
  const std::string records = "training/workspace-records/run/example";
  assignment.desired_state_json =
      json{{"plan", {{"storage_node_name", "storage"}, {"records_relative_root", records}}}}.dump();
  store.EnqueueHostAssignments({assignment});
  const auto release = store.ClaimNextHostAssignment("worker");
  Expect(release.has_value(), "claim workspace release");
  upload["assignment_id"] = release->id;
  upload["target_relative_path"] = records + "/files/job.log";
  ExpectStatus(tickets.IssueUpload("worker", upload), ServiceOutcome::Ok, "issued");
  upload["target_relative_path"] = records + "-other/files/job.log";
  denied(upload);
  store.UpdateHostAssignmentStatus(release->id, naim::HostAssignmentStatus::Applied);
  upload["target_relative_path"] = "../b.gguf";
  ExpectStatus(tickets.IssueUpload("worker", upload), ServiceOutcome::InvalidRequest,
               "bad_request");
}

void TestTrainingReads(const std::string& db_path, naim::ControllerStore& store) {
  const NodeTransferTickets tickets(db_path, store);
  const json file{{"storage_node_name", "storage"}, {"payload_kind", "directory"},
                  {"payload_source_path", "/srv/naim/inputs/data"},
                  {"manifest_source_path", "/srv/naim/inputs/list.json"}};
  const json archive{{"storage_node_name", "storage"}, {"archive_path", "/srv/naim//job.tar"}};
  const json config{{"executor_files", {file}}, {"model_artifact", archive}};
  json data{{"training_config", config}, {"job_id", "input"}};
  const int inspect = ClaimRead(store, "inspect", "model-training-inspect", data);
  json query{{"source_node_name", "storage"}, {"requester_assignment_id", inspect},
             {"source_paths", {"inputs/list.json", "inputs/data/a.bin", "job.tar"}}};
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(inspect, naim::HostAssignmentStatus::Applied);
  const int direct = ClaimRead(store, "training:input", "model-training-run", data);
  query["requester_assignment_id"] = direct;
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(direct, naim::HostAssignmentStatus::Applied);
  data["training_config"]["controller_workflow_inputs"] = true;
  const int old_direct = ClaimRead(store, "training:input", "model-training-run", data);
  query["requester_assignment_id"] = old_direct;
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(old_direct, naim::HostAssignmentStatus::Applied);

  data["controller_workflow_inputs"] = true;
  const int run = ClaimRead(store, "training:input", "model-training-run", data);
  query["requester_assignment_id"] = run;
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "issued");
  query["source_paths"] = {"job.tar/extra"};
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");

  const std::string sha(64, 'a'), manifest(64, 'b');
  const json output{{"path", "artifact"}, {"sha256", sha}, {"manifest_sha256", manifest}};
  const json report{{"job_id", "input"}, {"outputs", {{"model", output}}}};
  Expect(store.UpdateHostAssignmentProgress(run, json{{"report", report}}.dump()),
         "save source report");
  store.UpdateHostAssignmentStatus(run, naim::HostAssignmentStatus::Applied);
  const json plan{{"job_id", "input"}, {"source_assignment_id", run},
                  {"source_report_sha256", naim::ComputeSha256Hex(report.dump())},
                  {"storage_node_name", "storage"}};
  const int release = ClaimRead(store, "release", "model-training-workspace-release",
                                {{"plan", plan}});
  query["requester_assignment_id"] = release;
  query["source_paths"] = {"training/artifacts/manifests/" + manifest + ".json",
                           "training/artifacts/v2/" + sha + "/payload/model.bin"};
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "issued");
  query["source_paths"] = {"training/artifacts/v2/" + manifest + "/payload/model.bin"};
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(release, naim::HostAssignmentStatus::Applied);
}

void TestVerifiedTrainingInputs(const std::string& db_path, naim::ControllerStore& store) {
  const NodeTransferTickets tickets(db_path, store);
  const auto original_storage = *store.LoadRegisteredHost("storage");
  auto storage = original_storage;
  storage.capabilities_json = json{{"storage_root", "/srv/naim/"}}.dump();
  store.UpsertRegisteredHost(storage);
  const std::string sha(64, 'c');
  const std::string dataset_root = "/srv/naim/training/dataset";
  const std::string dataset_archive = dataset_root + "/package/dataset.tar";
  const json dataset{{"storage_node_name", "storage"}, {"archive_path", dataset_archive},
                     {"archive_sha256", sha}};
  const int producer = ClaimRead(store, "training:dataset", "model-training-run",
      {{"job_id", "dataset"}, {"method", "dataset_prepare"}, {"output_root", dataset_root}},
      "storage");
  const auto dataset_receipt = [&](const json& reference) {
    return json{{"report", {{"job_id", "dataset"}, {"assignment_id", producer},
                             {"status", "completed"}, {"inspection", {{"valid", true}}},
                             {"dataset_artifact", reference}}}}.dump();
  };
  Expect(store.UpdateHostAssignmentProgress(producer, dataset_receipt(dataset)),
         "save checked dataset");
  store.UpdateHostAssignmentStatus(producer, naim::HostAssignmentStatus::Applied);

  const int model_producer = ClaimRead(store, "training:model", "model-training-run",
      {{"job_id", "model"}, {"output_root", "/srv/naim/training/model"},
       {"training_config", {{"storage_publication", {{"node_name", "storage"},
                                                      {"relative_root", "training/archives"}}}}}},
      "compute");
  const auto relative = "training/archives/model/assignment-" +
                        std::to_string(model_producer) + ".tar";
  const json model{{"storage_node_name", "storage"}, {"archive_path", "/srv/naim//" + relative},
                   {"archive_sha256", sha}};
  const json report{{"job_id", "model"}, {"assignment_id", model_producer},
                    {"status", "completed"},
                    {"storage_publication", {{"node_name", "storage"}, {"status", "verified"},
                                             {"relative_path", relative}, {"archive_sha256", sha}}}};
  Expect(store.UpdateHostAssignmentProgress(model_producer, json{{"report", report}}.dump()),
         "save checked model");
  store.UpdateHostAssignmentStatus(model_producer, naim::HostAssignmentStatus::Applied);

  json config{{"dataset_artifact", dataset}, {"model_artifact", model}};
  for (const auto* type : {"model-training-run", "model-training-inspect"}) {
    const int reader = ClaimRead(store, "training:checked-inputs", type,
                                {{"training_config", config}});
    json query{{"source_node_name", "storage"}, {"requester_assignment_id", reader},
               {"source_paths", {dataset_archive, "/srv/naim/" + relative}}};
    const auto ticket = tickets.IssueFiles("worker", query);
    ExpectStatus(ticket, ServiceOutcome::Ok, "issued");
    ExpectStatus(tickets.CheckDownload("storage", {{"ticket_id", ticket.payload.at("ticket_id")}}),
                 ServiceOutcome::Ok, "valid");
    ExpectStatus(tickets.IssueFiles("compute", query), ServiceOutcome::Ok, "denied");
    query["source_paths"] = {dataset_root + "/another.tar"};
    ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");
    store.UpdateHostAssignmentStatus(reader, naim::HostAssignmentStatus::Applied);
  }

  config["dataset_artifact"]["archive_sha256"] = std::string(64, 'd');
  const int wrong_sha = ClaimRead(store, "training:wrong-input", "model-training-run",
                                {{"training_config", config}});
  ExpectStatus(tickets.IssueFiles("worker", {{"source_node_name", "storage"},
      {"requester_assignment_id", wrong_sha}, {"source_paths", {dataset_archive}}}),
      ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(wrong_sha, naim::HostAssignmentStatus::Applied);

  config["model_artifact"]["archive_path"] = "/srv/naim/other/../" + relative;
  for (const bool workflow_inputs : {false, true}) {
    const int traversal = ClaimRead(store, "training:traversal", "model-training-run",
        {{"training_config", config}, {"controller_workflow_inputs", workflow_inputs}});
    ExpectStatus(tickets.IssueFiles("worker", {{"source_node_name", "storage"},
        {"requester_assignment_id", traversal}, {"source_paths", {"/srv/naim/" + relative}}}),
        ServiceOutcome::Ok, "denied");
    store.UpdateHostAssignmentStatus(traversal, naim::HostAssignmentStatus::Applied);
  }
  store.UpsertRegisteredHost(original_storage);
}

void TestVerifiedTrainingFiles(const std::string& db_path, naim::ControllerStore& store) {
  const NodeTransferTickets tickets(db_path, store);
  const std::string sha(64, 'e'), manifest_sha(64, 'f');
  const std::string payload = "training/artifacts/v2/" + sha + "/payload";
  const std::string manifest = "training/artifacts/manifests/" + manifest_sha + ".json";
  naim::ModelTrainingJobRecord job;
  job.id = "checked-files";
  job.node_name = "compute";
  job.output_root = "/srv/naim/training/checked-files";
  job.status = "completed";
  job.training_config_json =
      json{{"storage_publication", {{"format", "files-v2"}, {"node_name", "storage"}}}}.dump();
  store.UpsertModelTrainingJob(job);
  const int producer = ClaimRead(store, "training:" + job.id, "model-training-run",
                                 {{"job_id", job.id}}, job.node_name);
  const json publication{{"type", "files-v2"}, {"status", "verified"}, {"node_name", "storage"},
                         {"manifest_sha256", manifest_sha}, {"size_bytes", 32}, {"file_count", 1},
                         {"manifest_relative_path", manifest}, {"payload_relative_path", payload},
                         {"payload_kind", "directory"}};
  const json artifact{
      {"artifact_contract_version", 2}, {"kind", "dataset"}, {"format", "fixture-v2"},
      {"sha256", sha}, {"dependencies", json::array()}, {"size_bytes", 32}, {"file_count", 1},
      {"path", job.output_root + "/data"}, {"manifest_path", job.output_root + "/data.json"},
      {"manifest_relative_path", "data.json"}, {"manifest_sha256", manifest_sha},
      {"storage_publication", publication}};
  const json report{{"job_id", job.id}, {"assignment_id", producer}, {"status", "completed"},
                    {"outputs", {{"data", artifact}}}, {"storage_publication", publication}};
  Expect(store.UpdateHostAssignmentProgress(producer, json{{"report", report}}.dump()),
         "save checked files");
  store.UpdateHostAssignmentStatus(producer, naim::HostAssignmentStatus::Applied);
  naim::controller::TrainingArtifacts(store).RegisterJob(job.id, "Checked files");

  json reference{{"storage_node_name", "storage"}, {"payload_kind", "directory"},
                 {"payload_source_path", "/srv/naim/" + payload}, {"sha256", sha},
                 {"manifest_source_path", "/srv/naim/" + manifest},
                 {"manifest_sha256", manifest_sha}};
  const auto claim = [&](const json& input) {
    return ClaimRead(store, "training:file-consumer", "model-training-run",
                     {{"training_config", {{"executor_files", {input}}}}});
  };
  const int reader = claim(reference);
  json query{{"source_node_name", "storage"}, {"requester_assignment_id", reader},
             {"source_paths", {manifest, payload + "/shard-0.bin"}}};
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "issued");
  query["source_paths"] = {payload + "-other/shard-0.bin"};
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(reader, naim::HostAssignmentStatus::Applied);

  reference["payload_source_path"] = "/srv/naim/training";
  const int broader = claim(reference);
  query["requester_assignment_id"] = broader;
  query["source_paths"] = {payload + "/shard-0.bin"};
  ExpectStatus(tickets.IssueFiles("worker", query), ServiceOutcome::Ok, "denied");
  store.UpdateHostAssignmentStatus(broader, naim::HostAssignmentStatus::Applied);
}

void TestModelFiles(naim::ControllerStore& store) {
  const ModelFileRequests requests(store);
  const std::string path = "/srv/naim/models/a.gguf";
  const json mount{{"source_node_name", "storage"}, {"source_path", path},
                   {"source_paths", {path, "/srv/naim/models/dir"}}};
  const json instance{{"node_name", "worker"}, {"app_model_mounts", {mount}}};
  const int reader = ClaimRead(store, "app", "apply-node-state", {{"instances", {instance}}});
  json query{{"source_node_name", "storage"}, {"requester_assignment_id", reader},
             {"source_path", "/srv/naim/models/dir/config.json"}};
  ExpectStatus(requests.RequestChunk("worker", query), ServiceOutcome::Ok, "queued");
  query["source_path"] = "/srv/naim/models/dir2/config.json";
  ExpectStatus(requests.RequestChunk("worker", query), ServiceOutcome::Ok, "denied");
  query["source_paths"] = {path, "/srv/naim/models/b.gguf"};
  ExpectStatus(requests.RequestManifest("worker", query), ServiceOutcome::Ok, "denied");
  const auto queued = requests.RequestChunk(
      "worker", {{"source_node_name", "storage"}, {"source_path", path},
                 {"requester_assignment_id", reader}, {"max_bytes", 0U}});
  ExpectStatus(queued, ServiceOutcome::Ok, "queued");
  Expect(queued.payload.at("max_bytes") == 4194304 && queued.payload.at("offset") == 0 &&
             queued.payload.at("source_path") == path,
         "wrong part of the file: " + queued.payload.dump());
  const json poll{{"assignment_id", queued.payload.at("assignment_id")}};
  ExpectStatus(requests.ReadChunk("worker", poll), ServiceOutcome::Ok, "pending");
  ExpectStatus(requests.ReadChunk("compute", poll), ServiceOutcome::Forbidden, "forbidden");
  ExpectStatus(requests.ReadManifest("worker", poll), ServiceOutcome::Ok, "not_found");
  ExpectStatus(requests.RequestChunk("worker", {{"requester_node_name", "compute"}}),
               ServiceOutcome::Forbidden, "forbidden");
  ExpectStatus(requests.RequestChunk("worker", {{"source_path", "/etc/passwd"}}),
               ServiceOutcome::Ok, "not_found");
  ExpectStatus(requests.RequestManifest("worker", json::object()), ServiceOutcome::Ok,
               "bad_request");
  const auto manifest = requests.RequestManifest(
      "worker", {{"source_node_name", "storage"}, {"requester_assignment_id", reader},
                 {"source_paths", {path, path}}});
  ExpectStatus(manifest, ServiceOutcome::Ok, "queued");
  Expect(manifest.payload.at("source_paths") == json{path}, "a path is in the list two times");
  store.UpdateHostAssignmentStatus(reader, naim::HostAssignmentStatus::Applied);
  ExpectStatus(requests.ReadChunk("worker", poll), ServiceOutcome::Ok, "denied");
  ExpectStatus(requests.ReadManifest("worker", {{"assignment_id", manifest.payload.at("assignment_id")}}),
               ServiceOutcome::Ok, "denied");
}

void TestLinkAddress() {
  const auto updated = NodeLinkAddress::Update(R"({"gpu_count":1})", "192.168.0.7");
  Expect(updated.has_value() &&
             json::parse(*updated) == json{{"gpu_count", 1}, {"link_address", "192.168.0.7"}},
         "the address was not added");
  for (const char* address : {"192.168.0.7", "127.0.0.1", "0.0.0.0", "::1", "::", "host", ""}) {
    Expect(!NodeLinkAddress::Update(*updated, address).has_value(),
           std::string("the address changed to ") + address);
  }
}

}  // namespace

int node_transfer_tests() {
  naim::InitializeCrypto();
  const TestFolder folder("node-transfer");
  const auto db_path = folder.DatabasePath();
  naim::ControllerStore store(db_path);
  store.Initialize();
  AddNode(store, "worker", "compute");
  AddNode(store, "compute", "compute");
  AddNode(store, "storage", "storage");
  TestPeerLinks(store);
  TestTickets(db_path, store);
  TestTrainingReads(db_path, store);
  TestVerifiedTrainingInputs(db_path, store);
  TestVerifiedTrainingFiles(db_path, store);
  TestModelFiles(store);
  TestLinkAddress();
  std::cout << "node transfer tests passed\n";
  return 0;
}

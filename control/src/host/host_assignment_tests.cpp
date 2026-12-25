#include <chrono>
#include <iostream>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>

#include "default_settings.h"
#include "naim/control/host/host_assignment_claims.h"
#include "naim/control/host/host_assignment_reports.h"
#include "naim/state/sqlite_store.h"
#include "test_folder.h"

using naim::HostAssignmentStatus;
using naim::controller::HostAssignmentClaims;
using naim::controller::HostAssignmentReports;
using nlohmann::json;

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class Fixture final {
 public:
  explicit Fixture(const std::string& name)
      : folder("host-assignment-" + name),
        store(folder.DatabasePath()),
        claims(folder.DatabasePath()),
        reports(folder.DatabasePath(), store, naim::test::kDefaultSettings.control) {
    store.Initialize();
  }

  // The assignment after a node has the lease of it.
  naim::HostAssignment Claim(const std::string& type, const std::string& plane, const json& payload,
                             const std::string& node = "worker-a", int generation = 0) {
    naim::HostAssignment assignment;
    assignment.node_name = node;
    assignment.assignment_type = type;
    assignment.plane_name = plane;
    assignment.desired_generation = generation;
    assignment.max_attempts = 3;
    assignment.desired_state_json = payload.dump();
    store.EnqueueHostAssignments({assignment}, "superseded");
    const auto claimed = claims.ClaimNext(store, node, {}, std::chrono::milliseconds(1));
    Expect(claimed.has_value() && claimed->assignment_type == type, "no claim of " + type);
    return *claimed;
  }

  naim::HostAssignment Load(const naim::HostAssignment& assignment) {
    return store.LoadHostAssignment(assignment.id).value();
  }

  const TestFolder folder;
  naim::ControllerStore store;
  HostAssignmentClaims claims;
  HostAssignmentReports reports;
};

void TestClaimAndReturn() {
  Fixture fixture("claim");
  Expect(!fixture.claims.ClaimNext(fixture.store, "worker-a", {}, std::chrono::milliseconds(1))
              .has_value(),
         "an empty queue gave an assignment");
  const auto claimed =
      fixture.Claim("model-artifact-read-chunk", "model-transfer:a", json::object());
  Expect(claimed.status == HostAssignmentStatus::Claimed, "the node does not have the lease");
  fixture.claims.Return(claimed, "connection closed");
  const auto returned = fixture.Load(claimed);
  Expect(returned.status == HostAssignmentStatus::Pending &&
             returned.status_message ==
                 "assignment claim response failed before delivery: connection closed",
         "the assignment is not in the queue again");
}

// The last assignment of each node gives the generation of the plane.
void TestAppliedGeneration() {
  Fixture fixture("generation");
  naim::DesiredState plane;
  plane.plane_name = "maglev";
  fixture.store.ReplaceDesiredState(plane, 4);
  const auto applied = [&] { return fixture.store.LoadPlane("maglev")->applied_generation; };
  const auto before = applied();
  const auto first = fixture.Claim("apply-node-state", "maglev", json::object(), "worker-a", 4);
  const auto second = fixture.Claim("apply-node-state", "maglev", json::object(), "worker-b", 4);
  Expect(fixture.reports.Applied(first, "done").at("updated") == true, "the result was refused");
  Expect(applied() == before, "one node gave the generation of the plane");
  fixture.reports.Applied(second, "done");
  Expect(applied() == 4, "the plane does not have the applied generation");
  Expect(fixture.reports.Applied(second, "again").at("updated") == false,
         "a closed assignment accepted a second result");
}

void TestTrainingJob() {
  Fixture fixture("training");
  naim::ModelTrainingJobRecord job;
  job.id = "train";
  job.node_name = "worker-a";
  job.status = "queued";
  fixture.store.UpsertModelTrainingJob(job);
  const auto status = [&] { return fixture.store.LoadModelTrainingJob("train")->status; };
  const json payload{{"job_id", "train"}};

  const auto first = fixture.Claim("model-training-run", "training:train", payload);
  fixture.reports.Progress(first, {{"phase", "epoch 1"}});
  Expect(status() == "running", "the progress did not start the job");
  auto stopping = *fixture.store.LoadModelTrainingJob("train");
  stopping.status = "stopping";
  fixture.store.UpsertModelTrainingJob(stopping);
  fixture.reports.Progress(first, {{"phase", "epoch 2"}});
  Expect(status() == "stopping", "a progress report replaced the stop request");
  const auto poll = fixture.reports.Progress(first, {{"control_poll", true}});
  Expect(poll.at("continue") == false && poll.size() == 3, "the node did not get the stop request");
  const auto retried = fixture.reports.Failed(first, "node restarts", true);
  Expect(retried.at("updated") == true && retried.at("retry") == true && status() == "stopping" &&
             fixture.Load(first).status == HostAssignmentStatus::Pending,
         "a new try changed the job");

  const auto second = fixture.Claim("model-training-run", "training:train", payload);
  Expect(second.id > first.id && fixture.Load(first).status == HostAssignmentStatus::Superseded,
         "the first assignment is still open");
  fixture.reports.Failed(second, "", false);
  const auto failed = *fixture.store.LoadModelTrainingJob("train");
  Expect(failed.status == "failed" && failed.error_message == "training job failed",
         "the job does not show the failure");

  const auto third = fixture.Claim("model-training-run", "training:train", payload);
  fixture.reports.Applied(third, "");
  Expect(status() == "completed", "the job is not complete");
  const auto closed = fixture.Load(third);
  Expect(fixture.reports.Applied(closed, "").at("updated") == true &&
             fixture.reports.Progress(closed, {{"phase", "late"}}).at("updated") == true &&
             status() == "completed",
         "the node cannot repeat the report of completed training");
}

void TestPairedTrainingFinalization() {
  Fixture fixture("paired-training");
  naim::ModelTrainingJobRecord job;
  job.id = "pair";
  job.node_name = "worker-a";
  job.status = "stopping";
  job.training_config_json = json{{"lora_peer_node", "worker-b"}}.dump();
  fixture.store.UpsertModelTrainingJob(job);
  json payload{{"job_id", job.id},
               {"lora_group", {{"id", "pair:1"}, {"rank", 0}, {"world_size", 2},
                               {"primary_node", "worker-a"}, {"peer_node", "worker-b"}}}};
  const auto primary = fixture.Claim("model-training-run", "training:pair", payload,
                                     "worker-a", 1);
  payload["lora_group"]["rank"] = 1;
  const auto peer = fixture.Claim("model-training-run", "training:pair", payload,
                                  "worker-b", 1);
  const auto allows = [&](const naim::HostAssignment &member, bool saving) {
    return fixture.reports.Progress(
        member, {{"control_poll", true}, {"saving_completed_work", saving}})
        .at("continue").get<bool>();
  };
  Expect(!allows(primary, false) && !allows(peer, false) &&
             allows(primary, true) && allows(peer, true),
         "a stop prevented one LoRA worker from settling its GPU lease");
  fixture.reports.Failed(peer, "peer stopped", false);
  Expect(!allows(primary, false) && allows(primary, true),
         "a failed peer prevented the primary from settling its GPU lease");
  fixture.reports.Failed(primary, "primary stopped", false);
  Expect(fixture.store.LoadModelTrainingJob(job.id)->status == "stopped",
         "two terminal LoRA assignments did not acknowledge a stop");
}

void TestTrainingGroupControl() {
  Fixture fixture("training-group");
  naim::ModelTrainingJobRecord job;
  job.id = "group";
  job.node_name = "worker-a";
  job.status = "running";
  const auto workers = json::array({
      {{"node_name", "worker-a"}, {"gpu_ids", json::array({"0", "1"})}},
      {{"node_name", "worker-b"}, {"gpu_ids", json::array({"0"})}}});
  job.training_config_json =
      json{{"training_placement", {{"mode", "joint"}, {"workers", workers}}}}.dump();
  fixture.store.UpsertModelTrainingJob(job);
  json payload{{"job_id", job.id},
               {"training_group", {{"id", "group:1"}, {"mode", "joint"},
                                    {"workers", workers}, {"node_index", 0},
                                    {"world_size", 3}, {"rank_offset", 0}}}};
  const auto first = fixture.Claim("model-training-run", "training:group",
                                   payload, "worker-a", 1);
  payload["training_group"]["node_index"] = 1;
  payload["training_group"]["rank_offset"] = 2;
  const auto second = fixture.Claim("model-training-run", "training:group",
                                    payload, "worker-b", 1);
  const auto may_continue = [&](const naim::HostAssignment &worker, bool save) {
    return fixture.reports.Progress(
        worker, {{"control_poll", true}, {"saving_completed_work", save}})
        .at("continue").get<bool>();
  };
  Expect(may_continue(first, false) && may_continue(second, false),
         "the workers could not continue an active joint group");
  fixture.reports.Failed(second, "training link failed", false);
  Expect(!may_continue(first, false) && may_continue(first, true),
         "the joint group did not stop compute and preserve the final receipt");
  Expect(fixture.store.LoadModelTrainingJob(job.id)->status == "running",
         "one worker changed a still active group to terminal");
  fixture.reports.Failed(first, "joint computation stopped", false);
  Expect(fixture.store.LoadModelTrainingJob(job.id)->status == "failed",
         "a group with failed compute did not become terminal");
}

void TestModelDownload() {
  Fixture fixture("download");
  naim::ModelLibraryDownloadJobRecord job;
  job.id = "download";
  job.node_name = "worker-a";
  job.status = "queued";
  fixture.store.UpsertModelLibraryDownloadJob(job);
  const auto load = [&] { return *fixture.store.LoadModelLibraryDownloadJob("download"); };
  const json payload{{"job_id", "download"}};

  const auto first = fixture.Claim("model-library-download", "model-library:download", payload);
  fixture.reports.Progress(first, {{"phase", "fetch"}, {"bytes_done", 5}, {"bytes_total", 10}});
  Expect(load().status == "running" && load().bytes_done == 5 && load().bytes_total == 10,
         "the progress of the download was lost");
  Expect(fixture.reports.Progress(first, {{"lease_only", true}}).at("updated") == true &&
             load().phase == "fetch",
         "a lease renewal changed the download");
  fixture.reports.Applied(first, "done");
  Expect(load().status == "completed" && load().bytes_done == 10, "the download is not complete");

  const auto second = fixture.Claim("model-library-download", "model-library:download", payload);
  fixture.reports.Failed(second, "disk error", false);
  Expect(load().status == "failed" && load().error_message == "disk error",
         "the download does not show the failure");
}

}  // namespace

int host_assignment_tests() {
  TestClaimAndReturn();
  TestAppliedGeneration();
  TestTrainingJob();
  TestPairedTrainingFinalization();
  TestTrainingGroupControl();
  TestModelDownload();
  std::cout << "host assignment tests passed\n";
  return 0;
}

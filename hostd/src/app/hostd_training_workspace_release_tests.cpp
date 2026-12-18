#include "naim/host/app/hostd_training_workspace_release.h"
#include "naim/runtime/training_workspace_policy.h"
#include "naim/security/crypto_utils.h"
#include "naim/state/sqlite_statement.h"
#include <chrono>
#include <fstream>
#include <future>
#include <memory>
#include <sqlite3.h>
#include <sstream>
#include <stdexcept>

namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

void Check(bool value, const char *message) {
  if (!value)
    throw std::runtime_error(message);
}
template <class Function> void Rejects(Function function, const char *message) {
  bool rejected = false;
  try {
    function();
  } catch (const std::exception &) {
    rejected = true;
  }
  Check(rejected, message);
}
void Write(const fs::path &path, const std::string &bytes) {
  fs::create_directories(path.parent_path());
  std::ofstream file(path);
  file << bytes;
}

struct Fixture {
  fs::path directory, storage, state, root, canonical;
  Json plan, payload;
  naim::hostd::TrainingFileReleaseIO io;
  int verifications = 0, publications = 0, removed = 0;
  Fixture() {
    directory =
        fs::temp_directory_path() /
        ("naim-workspace-release-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(directory);
    directory = fs::canonical(directory);
    storage = directory / "storage";
    state = directory / "state";
    root = storage / "training/workflows/run-one/job-one";
    canonical = directory / "canonical";
    Write(root / "model/weights.bin", "checked-model");
    Write(root / "checkpoint/optimizer.bin", "checked-optimizer");
    Write(root / "logs.jsonl", "{\"message\":\"complete\"}\n");
    Write(root / "reports/result.json", "{\"complete\":true}\n");
    Write(state / "node.key", "private-key-fixture");
    plan = {
        {"job_id", "job-one"},
        {"run_id", "run-one"},
        {"node_name", "compute"},
        {"source_assignment_id", 7},
        {"output_root", root.string()},
        {"storage_node_name", "storage-one"},
        {"records_relative_root", "training/workspace-records/run-one/job-one"},
        {"copies", Json::array({{{"path", (root / "model").string()}},
                                {{"path", (root / "checkpoint").string()}}})}};
    plan["release_key"] = naim::ComputeSha256Hex(plan.dump());
    payload = {{"plan", plan},
               {"_training_path_context",
                {{"storage_root", storage.string()},
                 {"state_root", state.string()},
                 {"private_key_path", (state / "node.key").string()}}}};
    io.inspect_containers = [] { return Json::array(); };
    io.remove_container = [&](const std::string &) { ++removed; };
    io.verify_outputs = [&] {
      ++verifications;
      Check(naim::ComputeFileSha256Hex((root / "model/weights.bin").string()) ==
                naim::ComputeSha256Hex("checked-model"),
            "model bytes changed");
      Check(naim::ComputeFileSha256Hex(
                (root / "checkpoint/optimizer.bin").string()) ==
                naim::ComputeSha256Hex("checked-optimizer"),
            "native state bytes changed");
      fs::create_directories(canonical / "artifacts");
      fs::copy_file(root / "model/weights.bin",
                    canonical / "artifacts/model.bin",
                    fs::copy_options::overwrite_existing);
      fs::copy_file(root / "checkpoint/optimizer.bin",
                    canonical / "artifacts/optimizer.bin",
                    fs::copy_options::overwrite_existing);
    };
    io.publish = [&](const fs::path &source, const std::string &relative,
                     const std::string &sha, std::uintmax_t size) {
      Check(fs::file_size(source) == size &&
                naim::ComputeFileSha256Hex(source.string()) == sha,
            "a retained record differs from its measured bytes");
      const auto destination = canonical / relative;
      fs::create_directories(destination.parent_path());
      fs::copy_file(source, destination, fs::copy_options::overwrite_existing);
      ++publications;
    };
  }
  ~Fixture() {
    std::error_code error;
    fs::remove_all(directory, error);
  }
  Json Run() { return naim::hostd::ReleaseTrainingWorkspace(payload, io); }
  Json Inventory() const {
    return naim::hostd::TrainingWorkspaceInventory(root, plan.at("copies"));
  }
  void AddManifests() {
    for (auto &copy : plan["copies"]) {
      const fs::path path(copy.at("path").get<std::string>());
      Json files = Json::array();
      for (const auto &entry : fs::directory_iterator(path))
        files.push_back({{"path", entry.path().filename().string()},
                         {"size_bytes", entry.file_size()}});
      const auto manifest =
          root / "manifests" / (path.filename().string() + ".json");
      const auto bytes = Json{{"files", files}}.dump();
      Write(manifest, bytes);
      copy["manifest_path"] = manifest.string();
      copy["manifest_sha256"] = naim::ComputeSha256Hex(bytes);
    }
  }
  // The plan must contain its manifests before the inventory is approved.
  void ApproveManualStop() {
    AddManifests();
    Approve("manual_stop", Inventory());
  }
  void Approve(const std::string &kind, const Json &inventory) {
    plan.erase("release_key");
    plan["operator_release"] = {{"kind", kind}, {"inventory", inventory}};
    plan["release_key"] = naim::TrainingWorkspaceReleaseKey(plan);
    payload["plan"] = plan;
  }
  void RemoveResults() {
    for (const auto *path : {"model", "checkpoint"})
      fs::remove_all(root / path);
    plan["copies"] = Json::array();
    io.verify_outputs = [&] { ++verifications; };
  }
  fs::path Records() const {
    return storage / plan.at("records_relative_root").get<std::string>();
  }
  void RestoreRecordCopies(bool ready = false) {
    fs::create_directories(Records().parent_path());
    fs::copy(canonical / plan.at("records_relative_root").get<std::string>(),
             Records(), fs::copy_options::recursive);
    const auto path = state / "training-workspace-releases" /
                      (plan.at("release_key").get<std::string>() + ".sqlite");
    sqlite3 *raw = nullptr;
    Check(sqlite3_open(path.c_str(), &raw) == SQLITE_OK,
          "release fixture journal is unavailable");
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> database(raw,
                                                                sqlite3_close);
    Json document;
    {
      naim::SqliteStatement query(
          raw, "SELECT document FROM release_state WHERE id=1");
      Check(query.StepRow(), "release fixture proof is unavailable");
      document = Json::parse(
          reinterpret_cast<const char *>(sqlite3_column_text(query.raw(), 0)));
    }
    if (ready)
      document["records_reclaim_ready"] = true;
    else
      document.erase("records_reclaim_ready");
    naim::SqliteStatement update(
        raw, "UPDATE release_state SET document=?1 WHERE id=1");
    update.BindText(1, document.dump());
    update.StepDone();
  }
  Json Container(bool owned, bool running) const {
    return {{"id", std::string(64, 'a')},
            {"state", {{"Running", running}}},
            {"mounts", Json::array({{{"Source", root.string()}}})},
            {"labels", owned ? Json{{"naim.training.job", "job-one"},
                                    {"naim.training.node", "compute"},
                                    {"naim.training.assignment", "7"},
                                    {"naim.training.output", root.string()}}
                             : Json::object()}};
  }
};
} // namespace

namespace {
Json Paths(const Json &inventory) {
  Json result = Json::array();
  for (const auto &item : inventory.at("unpublished"))
    result.push_back(item.at("path"));
  return result;
}

void TestOperatorInventory() {
  Fixture test;
  Rejects([&] { test.Inventory(); },
          "a copy without a manifest was accepted as published");
  test.AddManifests();
  Check(test.Inventory().at("unpublished").empty(),
        "published files or saved records were listed as unpublished");
  Write(test.root / "native/checkpoint-2/weights.bin", "unpublished");
  Write(test.root / "native/checkpoint-2/optimizer.bin", "state");
  Write(test.root / "native/checkpoint-2/state.json", "{}");
  Write(test.root / "inputs/data/payload", "checked input");
  Write(test.root / "artifact-cache/payload", "checked input");
  fs::create_directories(test.root / "native/published");
  fs::create_hard_link(test.root / "model/weights.bin",
                       test.root / "native/published/weights.bin");
  const auto inventory = test.Inventory();
  Check(Paths(inventory) == Json::array({"native/checkpoint-2"}) &&
            inventory.at("unpublished")[0].at("files") == 2 &&
            inventory.at("unpublished")[0].at("size_bytes") == 16 &&
            inventory.at("started") == true,
        "the inventory missed a checkpoint or listed published files");
  // Equal totals are not sufficient. The digest covers each file version.
  fs::remove(test.root / "native/checkpoint-2/optimizer.bin");
  Write(test.root / "native/checkpoint-2/replaced.bin", "state");
  const auto replaced = test.Inventory();
  Check(replaced.at("unpublished") == inventory.at("unpublished") &&
            replaced.at("files_sha256") != inventory.at("files_sha256"),
        "a replaced file kept the same inventory identity");
  // The same name and size do not identify the same file version.
  const auto file = test.root / "native/checkpoint-2/replaced.bin";
  fs::remove(file);
  Write(file, "other");
  const auto rewritten = test.Inventory();
  Check(rewritten.at("unpublished") == replaced.at("unpublished") &&
            rewritten.at("files_sha256") != replaced.at("files_sha256"),
        "a rewritten file kept the same inventory identity");
  // A published folder can contain files that its manifest does not include.
  Write(test.root / "model/extra.json", "{}");
  Write(test.root / "checkpoint/extra.bin", "extra");
  Check(Paths(test.Inventory()) ==
            Json::array({"checkpoint/extra.bin", "model/extra.json",
                         "native/checkpoint-2"}),
        "an unlisted file in a published folder was hidden");
  fs::remove(test.root / "model/extra.json");
  fs::remove(test.root / "checkpoint/extra.bin");
  Write(test.root / "model/weights.bin", "a different local size");
  Check(Paths(test.Inventory()).dump().find("model/weights.bin") !=
            std::string::npos,
        "a changed published file was hidden");
  Write(test.root / "model/weights.bin", "checked-model");
  const auto current = test.Inventory();
  {
    const auto manifest = test.root / "manifests/model.json";
    std::ifstream input(manifest);
    const std::string bytes((std::istreambuf_iterator<char>(input)), {});
    Write(manifest, "{\"files\":[]}");
    Rejects([&] { test.Inventory(); }, "a changed manifest was accepted");
    Write(manifest, bytes);
  }
  const Json request = {
      {"job_id", "job-one"},
      {"run_id", "run-one"},
      {"assignment_id", 7},
      {"output_root", test.root.string()},
      {"copies", test.plan.at("copies")},
      {"_training_path_context", test.payload.at("_training_path_context")}};
  const auto probe = naim::hostd::InspectTrainingWorkspace(request);
  Check(probe.at("inventory") == current && probe.at("assignment_id") == 7,
        "the worker inspection differs from its inventory");
  for (const auto &path : {test.storage, test.root.parent_path(),
                           test.root / "model", test.state}) {
    auto changed = request;
    changed["output_root"] = path.string();
    Rejects([&] { naim::hostd::InspectTrainingWorkspace(changed); },
            "an inspection read a different directory");
  }
}

void TestOperatorRelease() {
  {
    Fixture test;
    Write(test.root / "native/checkpoint-2/weights.bin", "unpublished");
    test.ApproveManualStop();
    Check(test.Run().at("released") && !fs::exists(test.root) &&
              test.verifications == 1,
          "the exact approved workspace could not be released");
  }
  {
    // This is the identity check of an older worker.
    Fixture test;
    test.ApproveManualStop();
    auto unsigned_plan = test.plan;
    unsigned_plan.erase("release_key");
    const auto old_key = naim::ComputeSha256Hex(unsigned_plan.dump());
    Check(test.plan.at("release_key") != old_key,
          "an older worker could accept an operator release");
    test.payload["plan"]["release_key"] = old_key;
    Rejects([&] { test.Run(); }, "a normal identity approved manual work");
    Check(fs::exists(test.root), "an invalid identity removed files");
  }
  for (const auto *change : {"new", "changed", "removed"}) {
    Fixture test;
    const auto weights = test.root / "native/checkpoint-2/weights.bin";
    Write(weights, "unpublished");
    test.ApproveManualStop();
    if (std::string(change) == "new")
      Write(test.root / "native/checkpoint-3/weights.bin", "new");
    else if (std::string(change) == "changed")
      Write(weights, "changed unpublished data");
    else
      fs::remove(weights);
    Rejects([&] { test.Run(); }, "a changed file list kept its old approval");
    Check(fs::exists(test.root / "model/weights.bin") &&
              test.verifications == 0 && test.publications == 0,
          "a changed file list started storage checks or removal");
  }
  {
    Fixture test;
    test.ApproveManualStop();
    const auto verify = test.io.verify_outputs;
    test.io.verify_outputs = [&, verify] {
      verify();
      Write(test.root / "native/checkpoint-3/weights.bin", "late");
    };
    test.io.inspect_containers = [&] {
      return Json::array({test.Container(true, false)});
    };
    Rejects([&] { test.Run(); },
            "a late checkpoint was removed without approval");
    Check(fs::exists(test.root / "native/checkpoint-3/weights.bin") &&
              fs::exists(test.root / "model/weights.bin") && test.removed == 0,
          "the second check ran after files or a container were removed");
  }
  {
    Fixture test;
    test.AddManifests();
    test.Approve("unknown", test.Inventory());
    Rejects([&] { test.Run(); }, "an unknown operator release was accepted");
    Check(fs::exists(test.root), "an unknown release removed files");
  }
  {
    Fixture test;
    test.RemoveResults();
    Write(test.root / "control.json", "{}");
    Write(test.root / "supervisor-7.json", "{}");
    Write(test.root / "training-job-7.json", "{}");
    Write(test.root / "training-report.json", "{}");
    Write(test.root / "inputs/data/payload", "checked input");
    const auto inventory = test.Inventory();
    Check(inventory.at("started") == false &&
              inventory.at("unpublished").empty(),
          "supervisor files or inputs showed a Training start");
    test.Approve("not_started", inventory);
    Check(test.Run().at("released") && !fs::exists(test.root),
          "confirmed unstarted work could not be released");
  }
  for (const auto *path :
       {"executor-request.json", "executor-console.log", "events.jsonl",
        "metrics.jsonl", "native", "reports/nested/result.json",
        "reports/weights.bin"}) {
    Fixture test;
    test.RemoveResults();
    if (std::string(path) == "native")
      fs::create_directories(test.root / path);
    else
      Write(test.root / path, "{}");
    const auto inventory = test.Inventory();
    Check(inventory.at("started") == true,
          "a file or folder did not show a possible Training start");
    test.Approve("not_started", inventory);
    Rejects([&] { test.Run(); }, "possibly started work was released");
    Check(fs::exists(test.root), "possibly started work lost its files");
  }
  {
    Fixture test;
    test.RemoveResults();
    fs::create_symlink(test.state, test.root / "link");
    Check(test.Inventory().at("started") == true &&
              fs::exists(test.state / "node.key"),
          "a link was accepted as unstarted work");
  }
  {
    const Json job = {{"training_config", {{"gpu_ids", Json::array()}}}};
    const Json report = {{"status", "failed"},
                         {"compute_status", "stopped"},
                         {"stop_reason", "operator_stop"},
                         {"checkpoints", Json::array()}};
    Json plan = {{"copies", Json::array()},
                 {"operator_release", {{"kind", "not_started"}}}};
    const auto accepts = [&](const Json &plan, const Json &report) {
      try {
        return naim::hostd::TrainingWorkspacePublicationReport(job, plan,
                                                               report)
            .at("outputs")
            .empty();
      } catch (const std::exception &) {
        return false;
      }
    };
    Check(accepts(plan, report), "the not-started receipt was rejected");
    auto changed = report;
    changed["executor_id"] = "fixture";
    Check(!accepts(plan, changed), "a started executor was accepted");
    changed = report;
    changed["checkpoints"].push_back("saved");
    Check(!accepts(plan, changed), "a saved checkpoint was accepted");
    auto other = plan;
    other["operator_release"]["kind"] = "manual_stop";
    Check(!accepts(other, report), "a different approval was accepted");
    other = plan;
    other["copies"].push_back({{"sha256", "copy"}});
    Check(!accepts(other, report), "a registered result was accepted");
    other = plan;
    other.erase("operator_release");
    Check(!accepts(other, report), "a release without approval was accepted");
  }
}
} // namespace

int hostd_training_workspace_release_tests() {
  TestOperatorInventory();
  TestOperatorRelease();
  {
    const Json job = {{"training_config",
                       {{"executor_manifest",
                         {{"id", "naim-files"},
                          {"operations",
                           {{{"id", "materialize"},
                             {"resources", {{"gpu", false}}},
                             {"outputs", {{{"type", "artifact"}}}}}}}}},
                        {"executor_operation", "materialize"},
                        {"gpu_ids", Json::array()}}}};
    Json plan = {{"copies", Json::array()}};
    Json report = {{"status", "failed"}, {"gpu_count", 0}};
    const auto original = report.dump();
    const auto publication =
        naim::hostd::TrainingWorkspacePublicationReport(job, plan, report);
    Check(publication.at("outputs").is_object() &&
              publication.at("outputs").empty() && report.dump() == original &&
              !report.contains("outputs"),
          "empty preparation publication changed the original worker receipt");
    report["gpu_count"] = 1;
    Rejects(
        [&] {
          naim::hostd::TrainingWorkspacePublicationReport(job, plan, report);
        },
        "GPU work without outputs was accepted for release");
    report["gpu_count"] = 0;
    plan["copies"].push_back({{"sha256", "result"}});
    Rejects(
        [&] {
          naim::hostd::TrainingWorkspacePublicationReport(job, plan, report);
        },
        "missing registered outputs were accepted for release");
    plan["copies"] = Json::array();
    auto unrelated = job;
    unrelated["training_config"]["executor_operation"] = "train";
    Rejects(
        [&] {
          naim::hostd::TrainingWorkspacePublicationReport(unrelated, plan,
                                                          report);
        },
        "model training without outputs was accepted for release");
  }
  {
    Json job = {
        {"training_config",
         {{"executor_manifest",
           {{"id", "calculation-runtime"},
            {"operations",
             {{{"id", "inspect"},
               {"category", "evaluate"},
               {"resources", {{"gpu", true}}},
               {"outputs", {{{"type", "report"}}, {{"type", "dataset"}}}}}}}}},
          {"executor_operation", "inspect"},
          {"gpu_ids", {"gpu-zero"}}}}};
    Json report = {{"status", "failed"}, {"gpu_count", 1}};
    Json plan = {{"copies", Json::array()}};
    const auto original = report.dump();
    const auto publication =
        naim::hostd::TrainingWorkspacePublicationReport(job, plan, report);
    Check(publication.at("outputs").empty() && report.dump() == original,
          "a failed check without learned state did not preserve its receipt");
    for (const auto *field : {"checkpoints", "materialized_replicas",
                              "checkpoint_recovery", "gpu_count", "status"}) {
      auto changed = report;
      if (std::string(field) == "gpu_count")
        changed[field] = 2;
      else if (std::string(field) == "status")
        changed[field] = "completed";
      else if (std::string(field) == "checkpoint_recovery")
        changed[field] = {{"status", "verified"}};
      else
        changed[field] = {{{"path", "retained-work"}}};
      Rejects(
          [&] {
            naim::hostd::TrainingWorkspacePublicationReport(job, plan, changed);
          },
          "failed check release accepted work or a mismatched GPU count");
    }
    auto &operation =
        job["training_config"]["executor_manifest"]["operations"][0];
    operation["category"] = "train";
    Rejects(
        [&] {
          naim::hostd::TrainingWorkspacePublicationReport(job, plan, report);
        },
        "a training operation was treated as disposable computation");
    operation["category"] = "evaluate";
    for (const auto *type : {"model", "checkpoint", "artifact"}) {
      operation["outputs"][0]["type"] = type;
      Rejects(
          [&] {
            naim::hostd::TrainingWorkspacePublicationReport(job, plan, report);
          },
          "an operation with model or unknown output was disposable");
    }
    operation["outputs"][0]["type"] = "cache";
    operation["category"] = "prepare";
    Check(naim::hostd::TrainingWorkspacePublicationReport(job, plan, report)
              .at("outputs")
              .empty(),
          "a failed derived cache without learned state was retained");
    plan["copies"].push_back({{"sha256", "registered-copy"}});
    Rejects(
        [&] {
          naim::hostd::TrainingWorkspacePublicationReport(job, plan, report);
        },
        "registered derived results were released without their outputs");
  }
  {
    const std::string id(64, 'a');
    const auto mount = [](const std::string &container,
                          const std::string &name) {
      return "1 0 8:8 /docker/containers/" + container + "/" + name + " /etc/" +
             name + " rw - ext4 /dev/data rw\n";
    };
    for (const auto &source :
         {std::string{}, mount(id, "hostname"),
          mount(id, "hostname") + mount(std::string(64, 'b'), "hosts"),
          mount(id, "hostname") + mount(id, "hostname") + mount(id, "hosts"),
          mount("not-a-container-id", "hostname") + mount(id, "hosts")}) {
      std::istringstream input(source);
      Check(naim::hostd::TrainingSupervisorContainerId(input).empty(),
            "incomplete or ambiguous kernel mounts identified a supervisor");
    }
    std::istringstream input(mount(id, "hostname") + mount(id, "hosts"));
    Check(naim::hostd::TrainingSupervisorContainerId(input) == id,
          "kernel bind mounts did not identify this worker container");
  }
  {
    Fixture test;
    test.io.supervisor_container_id = std::string(64, 'a');
    auto supervisor = test.Container(false, true);
    supervisor["mounts"][0]["Source"] = test.storage.string();
    test.io.inspect_containers = [&] { return Json::array({supervisor}); };
    Check(test.Run().at("released") && test.removed == 0,
          "the supervisor mount blocked release or the supervisor was removed");
  }
  {
    Fixture test;
    test.io.supervisor_container_id = std::string(64, 'b');
    auto foreign = test.Container(true, true);
    foreign["mounts"][0]["Source"] = test.storage.string();
    test.io.inspect_containers = [&] { return Json::array({foreign}); };
    Rejects([&] { test.Run(); },
            "foreign broad mounts escaped container protection");
    Check(fs::exists(test.root) && test.removed == 0,
          "a different active container lost its files");
  }
  {
    Fixture test;
    const auto receipt = test.Run();
    Check(receipt.at("released") && !fs::exists(test.root) &&
              fs::is_regular_file(test.canonical / "artifacts/model.bin") &&
              fs::is_regular_file(test.canonical / "artifacts/optimizer.bin") &&
              fs::is_regular_file(test.state / "node.key"),
          "release removed canonical model, native state or private worker "
          "files");
    const auto records =
        test.canonical / "training/workspace-records/run-one/job-one";
    Check(fs::is_regular_file(records / "files/logs.jsonl") &&
              fs::is_regular_file(records / "files/reports/result.json") &&
              naim::ComputeFileSha256Hex(
                  (records / "workspace-records.json").string()) ==
                  receipt.at("records_publication")
                      .at("manifest_sha256")
                      .get<std::string>(),
          "release lost logs, reports or their verified manifest");
    Check(!fs::exists(test.Records()),
          "release kept published record copies on the compute node");
    const auto count = test.publications;
    Check(test.Run() == receipt && test.verifications == 1 &&
              test.publications == count,
          "a repeated release changed its receipt or repeated finished work");
    const auto journal =
        test.state / "training-workspace-releases" /
        (test.plan.at("release_key").get<std::string>() + ".sqlite");
    Check((fs::status(journal).permissions() &
           (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none,
          "the release journal is not private");
  }
  {
    Fixture test;
    const auto receipt = test.Run();
    test.RestoreRecordCopies();
    const auto canonical =
        test.canonical /
        test.plan.at("records_relative_root").get<std::string>();
    Write(canonical / "files/logs.jsonl", "changed canonical copy");
    const auto count = test.publications;
    Check(test.Run() == receipt && !fs::exists(test.Records()) &&
              test.publications > count && test.verifications == 1 &&
              naim::ComputeFileSha256Hex(
                  (canonical / "files/logs.jsonl").string()) ==
                  naim::ComputeSha256Hex("{\"message\":\"complete\"}\n"),
          "old record copies were removed without renewed publication or "
          "changed the receipt");
  }
  {
    Fixture test;
    const auto receipt = test.Run();
    test.RestoreRecordCopies();
    auto publish = test.io.publish;
    test.io.publish = [](const auto &, const auto &, const auto &, auto) {
      throw std::runtime_error("record publication unavailable");
    };
    Rejects([&] { test.Run(); }, "unpublished old record copies were removed");
    Check(fs::is_regular_file(test.Records() / "files/logs.jsonl"),
          "failed canonical confirmation removed the local record");
    test.io.publish = publish;
    Check(
        test.Run() == receipt && !fs::exists(test.Records()),
        "old record confirmation could not retry without changing its receipt");
  }
  {
    Fixture test;
    test.Run();
    test.RestoreRecordCopies();
    Write(test.Records() / "files/logs.jsonl", "changed local record");
    Rejects([&] { test.Run(); }, "changed record copies were removed");
    Check(fs::is_regular_file(test.Records() / "files/logs.jsonl"),
          "changed record evidence was deleted");
  }
  {
    Fixture test;
    const auto receipt = test.Run();
    test.RestoreRecordCopies(true);
    fs::remove(test.Records() / "files/logs.jsonl");
    const auto count = test.publications;
    Check(test.Run() == receipt && !fs::exists(test.Records()) &&
              test.publications == count,
          "confirmed partial record removal could not resume");
  }
  {
    Fixture test;
    test.plan.erase("release_key");
    test.plan["storage_node_name"] = test.plan.at("node_name");
    test.plan["release_key"] = naim::ComputeSha256Hex(test.plan.dump());
    test.payload["plan"] = test.plan;
    const auto receipt = test.Run();
    Check(fs::is_regular_file(test.Records() / "files/logs.jsonl") &&
              test.Run() == receipt,
          "record cleanup removed the canonical node's records");
  }
  {
    Fixture test;
    test.io.verify_outputs = [] {
      throw std::runtime_error("canonical verification failed");
    };
    Rejects([&] { test.Run(); }, "unverified output was deleted");
    Check(fs::is_regular_file(test.root / "model/weights.bin"),
          "verification failure removed source files");
  }
  {
    Fixture test;
    auto publish = test.io.publish;
    test.io.publish = [](const auto &, const auto &, const auto &, auto) {
      throw std::runtime_error("transfer failed");
    };
    Rejects([&] { test.Run(); }, "unpublished records allowed deletion");
    Check(fs::exists(test.root),
          "record transfer failure removed source files");
    test.io.publish = publish;
    Check(test.Run().at("released"), "record publication could not retry");
  }
  for (const auto &[owned, running] :
       {std::pair{false, false}, std::pair{false, true},
        std::pair{true, true}}) {
    Fixture test;
    test.io.inspect_containers = [&] {
      return Json::array({test.Container(owned, running)});
    };
    Rejects([&] { test.Run(); },
            "an active or foreign container lost its workspace");
    Check(
        fs::exists(test.root) && test.verifications == 0 && test.removed == 0,
        "container protection ran after deletion or stopped another workload");
  }
  {
    Fixture test;
    test.io.inspect_containers = [&] {
      return Json::array({test.Container(true, false)});
    };
    Check(test.Run().at("released") && test.removed == 1,
          "completed owned container was not released");
  }
  {
    Fixture test;
    test.io.inspect_containers = []() -> Json {
      throw std::runtime_error("Docker unavailable");
    };
    Rejects([&] { test.Run(); }, "missing Docker state allowed deletion");
    Check(fs::exists(test.root), "missing Docker state removed files");
  }
  {
    Fixture test;
    const auto external = test.directory / "unrelated";
    fs::create_directories(external);
    Write(external / "keep.txt", "keep");
    fs::remove_all(test.root);
    fs::create_directory_symlink(external, test.root);
    Rejects([&] { test.Run(); },
            "a workspace link escaped the configured root");
    Check(fs::is_regular_file(external / "keep.txt"),
          "release removed files through a directory link");
  }
  {
    Fixture test;
    test.payload["plan"]["job_id"] = "another-job";
    Rejects([&] { test.Run(); },
            "a changed plan retained its old authorization identity");
    Check(fs::exists(test.root), "a changed plan removed files");
  }
  {
    Fixture test;
    int inspections = 0;
    test.io.inspect_containers = [&] {
      if (++inspections == 2) {
        fs::remove_all(test.root);
        throw std::runtime_error(
            "simulated exit after deletion, before acknowledgement");
      }
      return Json::array();
    };
    Rejects([&] { test.Run(); },
            "the simulated lost acknowledgement did not occur");
    Check(test.Run().at("released") && test.verifications == 1 &&
              fs::is_regular_file(test.canonical / "artifacts/optimizer.bin"),
          "the durable release proof could not recover a lost acknowledgement");
  }
  return 0;
}

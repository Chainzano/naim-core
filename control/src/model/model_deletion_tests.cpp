#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <unistd.h>

#include <nlohmann/json.hpp>

#include "naim/control/infra/controller_request_support.h"
#include "naim/control/infra/controller_time_support.h"
#include "naim/control/model/model_library_job_kind.h"
#include "naim/control/model/model_library_paths.h"
#include "naim/control/model/model_library_service.h"

namespace {

namespace fs = std::filesystem;
using naim::controller::ControllerTimeSupport;
using naim::controller::LlamaCppToolPaths;
using naim::controller::ModelDeletionRuntime;
using naim::controller::ModelLibraryJobKind;
using naim::controller::ModelLibraryPaths;
using naim::controller::ModelLibraryService;
using naim::controller::ModelLibrarySupport;
using naim::controller::ServiceOutcome;
using naim::controller::ServiceResult;
using nlohmann::json;
using Job = naim::ModelLibraryDownloadJobRecord;

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error("model_deletion_tests: " + message);
  }
}

// A deletion waits until the test runs it, and the remove of one name fails.
class TestRuntime final : public ModelDeletionRuntime {
 public:
  void Start(std::function<void()> job) const override {
    if (no_thread) {
      throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    }
    work.push_back(std::move(job));
  }
  void Remove(const fs::path& path, std::error_code& error) const override {
    if (path.filename() == refused) {
      error = std::make_error_code(std::errc::permission_denied);
    } else {
      fs::remove(path, error);
    }
  }

  bool no_thread = false;
  std::string refused;
  mutable std::vector<std::function<void()>> work;
};

// A model library in a new temporary folder.
class Library {
 public:
  Library() {
    static int number = 0;
    folder = fs::temp_directory_path() / ("naim-model-deletion-" + std::to_string(getpid()) +
                                          "-" + std::to_string(++number));
    fs::remove_all(folder);
    root = folder / "models";
    fs::create_directories(root);
    db = (folder / "controller.sqlite").string();
    setenv("NAIM_NODE_MODEL_LIBRARY_ROOTS", root.string().c_str(), 1);
    store = std::make_unique<naim::ControllerStore>(db);
    store->Initialize();
    service = Service();
  }
  ~Library() {
    unsetenv("NAIM_NODE_MODEL_LIBRARY_ROOTS");
    store.reset();
    std::error_code error;
    fs::remove_all(folder, error);
  }

  // A new service is a new Controller process.
  std::unique_ptr<ModelLibraryService> Service() {
    return std::make_unique<ModelLibraryService>(ModelLibrarySupport(requests),
                                                 LlamaCppToolPaths{}, runtime);
  }

  std::string File(const std::string& name) const {
    const auto path = root / name;
    fs::create_directories(path.parent_path());
    std::ofstream(path) << "fixture";
    return path.string();
  }
  std::string Folder(const std::string& name) const {
    File(name + "/config.json");
    File(name + "/model.safetensors");
    File(name + "/parts/tokenizer.json");
    return (root / name).string();
  }
  ServiceResult Delete(const std::string& path) const {
    return service->DeleteEntryByPath(db, path);
  }
  std::string AcceptedId(const std::string& path) const {
    const auto result = Delete(path);
    Expect(result.outcome == ServiceOutcome::Accepted,
           "the deletion was refused: " + result.payload.dump());
    return result.payload.at("job").at("id");
  }
  void RunWork() {
    auto jobs = std::move(runtime->work);
    runtime->work.clear();
    for (const auto& job : jobs) {
      job();
    }
  }
  Job Load(const std::string& id) const {
    const auto job = store->LoadModelLibraryDownloadJob(id);
    Expect(job.has_value(), "the job " + id + " is not stored");
    return *job;
  }
  json Listed(const std::string& id) const {
    const auto payload = service->BuildJobsPayload(db);
    for (const auto& job : payload.at("jobs")) {
      if (job.at("id") == id) {
        return job;
      }
    }
    throw std::runtime_error("model_deletion_tests: the list has no job " + id);
  }
  json Item(const std::string& path) const {
    const auto payload = service->BuildPayload(db);
    for (const auto& item : payload.at("items")) {
      if (item.at("path") == path) {
        return item;
      }
    }
    return nullptr;
  }
  Job AddJob(const std::string& id, const std::string& kind, const std::string& status,
             const std::string& target, const std::string& node = "") const {
    Job job;
    job.id = id;
    job.job_kind = kind;
    job.status = status;
    job.phase = status;
    job.model_id = id;
    job.node_name = node;
    job.target_root = fs::path(target).parent_path().string();
    job.target_paths = {target};
    job.created_at = ControllerTimeSupport::UtcNowSqlTimestamp();
    job.updated_at = job.created_at;
    store->UpsertModelLibraryDownloadJob(job);
    return job;
  }
  void AddPlane(const std::string& model_path) const {
    naim::DesiredState state;
    state.plane_name = "user-plane";
    state.plane_mode = naim::PlaneMode::Llm;
    naim::BootstrapModelSpec model;
    model.model_id = "fixture";
    model.served_model_name = "fixture";
    model.local_path = model_path;
    state.bootstrap_model = model;
    state.inference.runtime_engine = "llama.cpp";
    naim::NodeInventory node;
    node.name = "worker-a";
    state.nodes.push_back(node);
    naim::InstanceSpec infer;
    infer.name = "infer-user-plane";
    infer.role = naim::InstanceRole::Infer;
    infer.plane_name = state.plane_name;
    infer.node_name = node.name;
    state.instances.push_back(infer);
    store->ReplaceDesiredState(state, 1);
  }
  std::optional<naim::HostAssignment> Assignment(const std::string& node) const {
    for (const auto& assignment : store->LoadHostAssignments(node, std::nullopt)) {
      if (assignment.assignment_type == "model-library-delete") {
        return assignment;
      }
    }
    return std::nullopt;
  }

  naim::controller::ControllerRequestSupport requests;
  fs::path folder;
  fs::path root;
  std::string db;
  std::shared_ptr<TestRuntime> runtime = std::make_shared<TestRuntime>();
  std::unique_ptr<naim::ControllerStore> store;
  std::unique_ptr<ModelLibraryService> service;
};

constexpr const char* kNodeModel = "/naim-deletion-test/storage/models/fixture.gguf";

// A model of a completed download on a node. The test host has no such file.
std::string AcceptNodeDeletion(const Library& library) {
  library.AddJob("node-download", "download", "completed", kNodeModel, "store01");
  return library.AcceptedId(kNodeModel);
}

void TestPathsAndKinds() {
  Expect(ModelLibraryPaths::Overlap({"/m/a"}, {"/m/a/b"}) &&
             ModelLibraryPaths::Overlap({"/m/a/b"}, {"/m/a/"}) &&
             !ModelLibraryPaths::Overlap({"/m/a"}, {"/m/ab"}),
         "the overlap of paths is wrong");
  Job job;
  job.job_kind = " Quantization ";
  Expect(ModelLibraryJobKind::IsQuantization(job), "the text of the kind is not cleaned");
  job.job_kind = "other";
  Expect(ModelLibraryJobKind::Of(job) == "other" && !ModelLibraryJobKind::MakesFiles(job),
         "an unknown kind acts as a download");
}

void TestLocalDeletion() {
  Library library;
  const auto folder = library.Folder("model");
  const auto kept = library.File("kept.gguf");
  const auto accepted = library.Delete(folder);
  Expect(accepted.outcome == ServiceOutcome::Accepted &&
             accepted.payload.at("status") == "queued" && accepted.payload.at("path") == folder &&
             accepted.payload.at("job").at("job_kind") == "deletion" && fs::exists(folder),
         "the answer of a deletion is wrong: " + accepted.payload.dump());
  const std::string id = accepted.payload.at("job").at("id");
  auto listed = library.Listed(id);
  Expect(listed.at("can_stop") == false && listed.at("can_resume") == false &&
             listed.at("can_delete") == false && listed.at("deleted_paths").empty(),
         "a queued deletion offers a wrong action: " + listed.dump());

  library.RunWork();
  listed = library.Listed(id);
  Expect(!fs::exists(folder) && fs::exists(kept) && listed.at("status") == "completed" &&
             listed.at("deleted_paths").size() == 3 && listed.at("remaining_paths").empty() &&
             listed.at("can_delete") == true,
         "the deletion is not complete: " + listed.dump());
  Expect(library.Item(folder).is_null() && !library.Item(kept).is_null(),
         "the catalog does not show the files that exist");
}

void TestRefusalsInTheRequest() {
  Library library;
  const auto model = library.File("model.gguf");
  const auto outside = (library.folder / "outside.gguf").string();
  std::ofstream(outside) << "fixture";
  Expect(library.Delete("model.gguf").outcome == ServiceOutcome::InvalidRequest &&
             library.Delete(outside).outcome == ServiceOutcome::NotFound &&
             library.Delete(library.root.string()).outcome == ServiceOutcome::NotFound &&
             library.Delete(model + ".other").outcome == ServiceOutcome::NotFound,
         "a wrong path was accepted");
  library.AddPlane(model);
  const auto used = library.Delete(model);
  Expect(used.outcome == ServiceOutcome::Conflict &&
             used.payload.at("referenced_by") == json::array({"user-plane"}),
         "a model that a plane uses was accepted");
  Expect(library.store->LoadModelLibraryDownloadJobs().empty() && library.runtime->work.empty() &&
             fs::exists(model) && fs::exists(outside),
         "a refused deletion has a job");
}

// A plane can use one file of a model folder.
void TestPlaneUsesFileInFolder() {
  Library library;
  const auto folder = library.Folder("model");
  library.AddPlane(folder + "/model.safetensors");
  Expect(library.Delete(folder).outcome == ServiceOutcome::Conflict,
         "a folder with a file that a plane uses was accepted");
}

// A run saves the model after the deletion was accepted.
void SaveTrainingModel(naim::ControllerStore& store, const std::string& path) {
  const json result{{"sha256", std::string(64, 'a')},
                    {"library_run_id", "run"},
                    {"library_name", "saved"},
                    {"model_path", path}};
  store.UpsertModelTrainingRun(
      {"run", json{{"id", "run"}, {"stages", json::array({{{"result", result}}})}}.dump()});
}

void TestSecondCheckBeforeTheDelete() {
  for (const std::string change :
       {"plane", "training", "saved model", "new file", "other folder"}) {
    Library library;
    const auto folder = library.Folder("model");
    const auto id = library.AcceptedId(folder);
    if (change == "plane") {
      library.AddPlane(folder);
    } else if (change == "training") {
      naim::ModelTrainingJobRecord training;
      training.id = "training";
      training.status = "running";
      training.base_model_path = folder;
      library.store->UpsertModelTrainingJob(training);
    } else if (change == "saved model") {
      SaveTrainingModel(*library.store, folder);
    } else if (change == "new file") {
      library.File("model/new.json");
    } else {
      // The same names, but the path is now a link to another folder.
      const auto other = library.folder / "other";
      fs::rename(folder, other);
      fs::create_directory_symlink(other, folder);
    }
    library.RunWork();
    const auto job = library.Load(id);
    Expect(job.status == "failed" && !job.error_message.empty() &&
               fs::exists(fs::path(folder) / "config.json") &&
               fs::exists(fs::path(folder) / "parts/tokenizer.json"),
           "files were deleted after a change: " + change);
  }
}

void TestOneDeletionForEachPath() {
  Library library;
  const auto folder = library.Folder("model");
  const auto id = library.AcceptedId(folder);
  Expect(library.AcceptedId(folder) == id && library.runtime->work.size() == 1,
         "a second request made a second job");
  library.RunWork();
  Expect(library.Delete(folder).outcome == ServiceOutcome::NotFound,
         "a deleted model was found again");
  library.Folder("model");
  Expect(library.AcceptedId(folder) != id, "a finished job was used again");
}

void TestOtherJobsExclude() {
  Library library;
  const auto folder = library.Folder("model");
  const auto target = folder + "/model.safetensors";
  for (const std::string kind : {"download", "quantization"}) {
    for (const std::string status : {"queued", "running", "stopping"}) {
      library.AddJob("writer", kind, status, target, "store01");
      Expect(library.Delete(folder).outcome == ServiceOutcome::Conflict,
             "a deletion started during a job: " + kind + " " + status);
    }
  }
  library.store->DeleteModelLibraryDownloadJob("writer");
  const auto source = library.File("source.gguf");
  auto reader = library.AddJob("reader", "quantization", "running",
                               (library.root / "out" / "result.gguf").string(), "store01");
  reader.source_urls = {source};
  library.store->UpsertModelLibraryDownloadJob(reader);
  Expect(library.Delete(source).outcome == ServiceOutcome::Conflict,
         "a deletion started while a quantization reads the model");

  // The other direction: the deletion came first.
  library.AcceptedId(folder);
  const auto download = library.service->EnqueueDownload(
      library.db,
      {{"model_id", "fixture"},
       {"target_root", library.root.string()},
       {"target_subdir", "model"},
       {"source_urls", json::array({"file:///naim-deletion-test/model.safetensors"})}});
  Expect(download.outcome == ServiceOutcome::Conflict &&
             download.payload.at("job").at("job_kind") == "deletion",
         "a download started during the deletion: " + download.payload.dump());
  reader.status = "stopped";
  reader.node_name.clear();
  reader.source_urls = {target};
  library.store->UpsertModelLibraryDownloadJob(reader);
  Expect(library.service->ResumeDownloadJob(library.db, "reader").outcome ==
                 ServiceOutcome::Conflict &&
             library.Load("reader").status == "stopped",
         "a quantization was resumed during the deletion of its source");
  const auto model = library.File("quantize.gguf");
  library.AcceptedId(model);
  const auto quantization = library.service->EnqueueQuantization(
      library.db, {{"source_path", model}, {"quantization", "Q8_0"}, {"replace_existing", true}});
  Expect(quantization.outcome == ServiceOutcome::Conflict &&
             quantization.payload.at("job").at("job_kind") == "deletion",
         "a quantization started during the deletion: " + quantization.payload.dump());
}

void TestControllerRestart() {
  for (const std::string status : {"queued", "running"}) {
    Library library;
    const auto folder = library.Folder("model");
    auto job = library.Load(library.AcceptedId(folder));
    job.status = status;
    library.store->UpsertModelLibraryDownloadJob(job);
    if (status == "running") {
      fs::remove(folder + "/parts/tokenizer.json");
    }
    library.runtime->work.clear();

    library.service = library.Service();
    library.service->EndInterruptedJobs(library.db);
    library.service->BuildPayload(library.db);
    const auto listed = library.Listed(job.id);
    const std::size_t deleted = status == "running" ? 1 : 0;
    Expect(listed.at("status") == "failed" &&
               listed.at("error_message").get<std::string>().contains("Controller stopped") &&
               listed.at("deleted_paths").size() == deleted &&
               listed.at("remaining_paths").size() == 3 - deleted,
           "the interrupted deletion is wrong: " + listed.dump());
    Expect(library.runtime->work.empty() && fs::exists(folder + "/model.safetensors"),
           "the deletion started again without a request");
    Expect(library.Load(library.AcceptedId(folder)).status == "queued",
           "a new request was refused");
    library.RunWork();
    Expect(!fs::exists(folder), "the new request did not delete the files");
  }
}

void TestDeletionStopsInTheMiddle() {
  Library library;
  const auto folder = library.Folder("model");
  library.runtime->refused = "model.safetensors";
  const auto id = library.AcceptedId(folder);
  library.RunWork();
  const auto listed = library.Listed(id);
  Expect(listed.at("status") == "failed" &&
             listed.at("deleted_paths") == json::array({folder + "/config.json"}) &&
             listed.at("remaining_paths") ==
                 json::array({folder + "/model.safetensors", folder + "/parts/tokenizer.json"}),
         "the list of the files is wrong: " + listed.dump());
  const auto item = library.Item(folder);
  Expect(!item.is_null() && item.at("format") == "incomplete" &&
             item.at("size_bytes") == 2 * std::string("fixture").size(),
         "the catalog does not show the files that are left: " + item.dump());
  // The record makes the files visible, so it stays until they are gone.
  Expect(library.service->DeleteDownloadJob(library.db, id).outcome == ServiceOutcome::Conflict &&
             !library.Item(folder).is_null(),
         "the files that are left went out of the catalog");
  library.runtime->refused.clear();
  library.AcceptedId(folder);
  library.RunWork();
  Expect(library.service->DeleteDownloadJob(library.db, id).outcome == ServiceOutcome::Ok,
         "the old record could not be removed");
  Expect(!fs::exists(folder) && library.Item(folder).is_null(),
         "the files that were left could not be deleted");
}

// The files on the controller host also belong to a completed node download.
void TestPartOfANodeDownload() {
  Library library;
  const auto folder = library.Folder("model");
  auto download = library.AddJob("node-download", "download", "completed",
                                 folder + "/config.json", "store01");
  download.desired_output_format = "model-directory";
  download.target_paths.push_back(folder + "/model.safetensors");
  library.store->UpsertModelLibraryDownloadJob(download);
  library.runtime->refused = "config.json";
  library.AcceptedId(folder);
  library.RunWork();
  Expect(library.store->LoadModelLibraryDownloadJob("node-download").has_value(),
         "a deletion that deleted nothing removed the download");
  library.runtime->refused = "model.safetensors";
  library.AcceptedId(folder);
  library.RunWork();
  const auto item = library.Item(folder);
  Expect(!item.is_null() && item.at("format") == "incomplete",
         "a model with deleted files looks complete: " + item.dump());
}

void TestJobActions() {
  Library library;
  const auto folder = library.Folder("model");
  const auto id = library.AcceptedId(folder);
  const auto& service = *library.service;
  Expect(service.StopDownloadJob(library.db, id).outcome == ServiceOutcome::Conflict &&
             service.ResumeDownloadJob(library.db, id).outcome == ServiceOutcome::Conflict &&
             service.DeleteDownloadJob(library.db, id).outcome == ServiceOutcome::Conflict &&
             library.Load(id).status == "queued",
         "an action changed a queued deletion");
  library.runtime->refused = "config.json";
  library.RunWork();
  const auto resumed = service.ResumeDownloadJob(library.db, id);
  Expect(resumed.outcome == ServiceOutcome::Conflict &&
             resumed.payload.at("message").get<std::string>().contains("deletion"),
         "a failed deletion was resumed");
  Expect(service.HideDownloadJob(library.db, id).outcome == ServiceOutcome::Ok &&
             library.Load(id).hidden,
         "a failed deletion could not be hidden");
  for (const auto& entry : fs::recursive_directory_iterator(library.root)) {
    Expect(!entry.path().filename().string().starts_with(".naim-model-job-"),
           "a deletion has a metadata file");
  }
  Expect(service.DeleteDownloadJob(library.db, id).outcome == ServiceOutcome::Ok &&
             !library.store->LoadModelLibraryDownloadJob(id) &&
             fs::exists(folder + "/config.json"),
         "the delete of the record deleted model files");
}

// Code that reads the table as downloads does not see a deletion or a kind
// that it does not know.
void TestReadersLeaveTheKindOut() {
  for (const std::string kind : {"deletion", "other"}) {
    Library library;
    const auto other_root = library.folder / "other-root";
    fs::create_directories(other_root);
    std::ofstream(other_root / "found.gguf") << "fixture";
    const auto model = library.File("model.gguf");
    library.AddJob("completed", kind, "completed", kNodeModel, "store01");
    library.AddJob("failed", kind, "failed", model);
    library.AddJob("root", kind, "failed", (other_root / "absent.gguf").string());
    Expect(library.Item(kNodeModel).is_null() &&
               library.Delete(kNodeModel).outcome == ServiceOutcome::NotFound,
           "a completed job made a catalog item: " + kind);
    Expect(!library.Item(model).is_null(), "a failed job hides a model: " + kind);
    Expect(library.Item((other_root / "found.gguf").string()).is_null(),
           "a job added a root: " + kind);

    // The partial file of a download stays only for another download.
    const auto partial = library.File("partial.gguf.part");
    const auto target = (library.root / "partial.gguf").string();
    library.AddJob("download", "download", "failed", target);
    library.AddJob("same", kind, "failed", target);
    Expect(library.service->DeleteDownloadJob(library.db, "download").outcome ==
                   ServiceOutcome::Ok &&
               !fs::exists(partial),
           "a job kept the partial file of a download: " + kind);
  }
}

void TestResumeLeavesTheKindOut() {
  for (const std::string kind : {"deletion", "other"}) {
    Library library;
    const auto model = library.File("model.gguf");
    library.AddJob("job", kind, "queued", model);
    library.service = library.Service();
    library.service->BuildPayload(library.db);
    // A download that started would change its record in its own thread.
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    Expect(library.Load("job").status == "queued" && library.runtime->work.empty() &&
               fs::exists(model),
           "the resume of the jobs started the kind " + kind);
  }
}

void TestMetadataFilesLeaveTheKindOut() {
  Library library;
  for (const std::string kind : {"download", "deletion", "other"}) {
    std::ofstream(library.root / (".naim-model-job-" + kind + ".json"))
        << json{{"id", kind},
                {"job_kind", kind},
                {"status", "stopped"},
                {"target_root", library.root.string()},
                {"target_paths", json::array({(library.root / "model.gguf").string()})}};
  }
  library.service->BuildPayload(library.db);
  Expect(library.store->LoadModelLibraryDownloadJob("download").has_value(),
         "the fixture download was not recovered");
  Expect(!library.store->LoadModelLibraryDownloadJob("deletion") &&
             !library.store->LoadModelLibraryDownloadJob("other"),
         "a metadata file made a job of a wrong kind");
}

void TestStorageFailoverLeavesTheKindOut() {
  Library library;
  const auto id = AcceptNodeDeletion(library);
  naim::RegisteredHostRecord host;
  host.node_name = "storage2";
  host.registration_state = "registered";
  host.session_state = "connected";
  host.derived_role = "storage";
  host.session_expires_at = ControllerTimeSupport::SqlTimestampAfterSeconds(600);
  host.last_heartbeat_at = ControllerTimeSupport::UtcNowSqlTimestamp();
  host.capabilities_json = json{{"storage_root", "/naim-deletion-test/second"},
                                {"storage_total_bytes", 1ULL << 40},
                                {"storage_free_bytes", 1ULL << 39}}
                               .dump();
  library.store->UpsertRegisteredHost(host);
  // The first storage node is not registered, so a download moves.
  auto moves = library.AddJob("moves", "download", "queued",
                              "/naim-deletion-test/storage/moves.gguf", "store01");
  moves.bytes_total = 1;
  library.store->UpsertModelLibraryDownloadJob(moves);
  library.service->BuildPayload(library.db);
  Expect(library.Load("moves").node_name == "storage2", "the fixture download did not move");
  const auto job = library.Load(id);
  Expect(job.node_name == "store01" && job.status == "queued" &&
             job.target_paths == std::vector<std::string>{kNodeModel},
         "the storage failover moved a deletion");
}

void TestNodeDeletion() {
  Library library;
  const auto id = AcceptNodeDeletion(library);
  Expect(library.AcceptedId(kNodeModel) == id, "a second request made a second node job");
  const auto claimed = library.store->ClaimNextHostAssignment("store01");
  Expect(claimed && claimed->assignment_type == "model-library-delete" &&
             claimed->max_attempts == 1,
         "the node did not get one attempt");
  Expect(!ModelLibraryService::BeginRemoteDelete(*library.store, *claimed) &&
             library.Load(id).status == "running",
         "the node could not start the deletion");
  library.store->TransitionClaimedHostAssignment(claimed->id,
                                                 naim::HostAssignmentStatus::Applied, "");
  ModelLibraryService::ApplyRemoteDeleteResult(*library.store, *claimed, true, "");
  Expect(library.Load(id).status == "completed" &&
             !library.store->LoadModelLibraryDownloadJob("node-download") &&
             library.Item(kNodeModel).is_null(),
         "the deletion must stay as the record, and the download must go");
}

void TestSecondCheckForTheNode() {
  Library library;
  AcceptNodeDeletion(library);
  const auto assignment = library.Assignment("store01");
  auto changed = *assignment;
  auto payload = json::parse(changed.desired_state_json);
  payload["paths"] = json::array({"/naim-deletion-test/storage/models"});
  changed.desired_state_json = payload.dump();
  Expect(ModelLibraryService::BeginRemoteDelete(*library.store, changed).has_value(),
         "the node deletes a path that was not accepted");
  SaveTrainingModel(*library.store, kNodeModel);
  const auto saved = ModelLibraryService::BeginRemoteDelete(*library.store, *assignment);
  Expect(saved && saved->contains("saved training model"), "the node deletes a saved model");
  library.AddPlane(kNodeModel);
  const auto refusal = ModelLibraryService::BeginRemoteDelete(*library.store, *assignment);
  Expect(refusal && refusal->contains("user-plane"), "the node deletes a model in use");
}

void TestNodeDeletionEndsWithoutAResult() {
  for (const std::string end : {"restart", "lease", "silent", "not connected"}) {
    Library library;
    const auto id = AcceptNodeDeletion(library);
    if (end == "restart") {
      library.service = library.Service();
      library.service->EndInterruptedJobs(library.db);
      Expect(!library.store->ClaimNextHostAssignment("store01"),
             "the node still got the deletion after the restart");
    } else if (end == "not connected") {
      auto job = library.Load(id);
      job.updated_at = "2026-01-01 00:00:00";
      library.store->UpsertModelLibraryDownloadJob(job);
    } else {
      const auto claimed = library.store->ClaimNextHostAssignment("store01");
      Expect(claimed && !ModelLibraryService::BeginRemoteDelete(*library.store, *claimed),
             "the fixture did not start");
      library.service = library.Service();
      library.service->EndInterruptedJobs(library.db);
      Expect(library.Load(id).status == "running", "the node is still at work");
      if (end == "lease") {
        library.store->TransitionClaimedHostAssignment(
            claimed->id, naim::HostAssignmentStatus::Failed, "lease expired");
      } else {
        auto job = library.Load(id);
        job.updated_at = "2026-01-01 00:00:00";
        library.store->UpsertModelLibraryDownloadJob(job);
      }
    }
    const auto listed = library.Listed(id);
    Expect(listed.at("status") == "failed" && !listed.at("error_message").empty() &&
               !library.Item(kNodeModel).is_null(),
           "the deletion did not end (" + end + "): " + listed.dump());
    Expect(library.Load(library.AcceptedId(kNodeModel)).status == "queued",
           "a new request was refused: " + end);
  }
}

// Hostd renews its lease while it deletes. A long deletion does not end.
void TestNodeGivesSignsOfLife() {
  Library library;
  const auto id = AcceptNodeDeletion(library);
  const auto claimed = library.store->ClaimNextHostAssignment("store01");
  Expect(claimed && !ModelLibraryService::BeginRemoteDelete(*library.store, *claimed),
         "the fixture did not start");
  auto job = library.Load(id);
  job.updated_at = "2026-01-01 00:00:00";
  library.store->UpsertModelLibraryDownloadJob(job);
  ModelLibraryService::ApplyRemoteDeleteProgress(*library.store, *claimed,
                                                 {{"lease_only", true}});
  Expect(library.Listed(id).at("status") == "running", "a live deletion ended");
}

void TestStoppingJobAfterARestart() {
  Library library;
  const auto model = library.File("model.gguf");
  library.AddJob("stopping", "download", "stopping", model);
  library.service = library.Service();
  library.service->EndInterruptedJobs(library.db);
  Expect(library.Load("stopping").status == "stopped", "the job stays in the state stopping");
}

void TestNoThread() {
  Library library;
  const auto model = library.File("model.gguf");
  library.runtime->no_thread = true;
  Expect(library.Delete(model).outcome == ServiceOutcome::InternalError &&
             library.store->LoadModelLibraryDownloadJobs().front().status == "failed" &&
             fs::exists(model),
         "a deletion without a thread stays queued");
}

// The node finished, but its answer came after the time limit.
void TestLateNodeResult() {
  Library library;
  const auto id = AcceptNodeDeletion(library);
  const auto assignment = *library.Assignment("store01");
  ModelLibraryService::ApplyRemoteDeleteResult(*library.store, assignment, false, "no answer");
  Expect(library.Load(id).status == "failed", "the fixture did not fail");
  ModelLibraryService::ApplyRemoteDeleteProgress(
      *library.store, assignment, {{"model_library_delete", {{"deleted", {kNodeModel}}}}});
  Expect(library.Load(id).status == "completed" && library.Item(kNodeModel).is_null(),
         "the late result was lost");
}

}  // namespace

int model_deletion_tests() {
  TestPathsAndKinds();
  TestLocalDeletion();
  TestRefusalsInTheRequest();
  TestPlaneUsesFileInFolder();
  TestSecondCheckBeforeTheDelete();
  TestOneDeletionForEachPath();
  TestOtherJobsExclude();
  TestControllerRestart();
  TestDeletionStopsInTheMiddle();
  TestPartOfANodeDownload();
  TestJobActions();
  TestReadersLeaveTheKindOut();
  TestResumeLeavesTheKindOut();
  TestMetadataFilesLeaveTheKindOut();
  TestStorageFailoverLeavesTheKindOut();
  TestNodeDeletion();
  TestSecondCheckForTheNode();
  TestNodeDeletionEndsWithoutAResult();
  TestNodeGivesSignsOfLife();
  TestStoppingJobAfterARestart();
  TestNoThread();
  TestLateNodeResult();
  std::cout << "model_deletion_tests passed\n";
  return 0;
}

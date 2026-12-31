#include "naim/runtime/worker/worker_job_plane.h"

#include <fcntl.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/magic.h>
#include <sys/vfs.h>
#endif

#include <algorithm>
#include <cerrno>
#include <filesystem>
#include <stdexcept>
#include <string_view>
#include <utility>

#include "naim/state/desired_state_repository.h"
#include "naim/state/plane_repository.h"
#include "naim/state/sqlite_store_schema.h"
#include "naim/state/store_transaction.h"

namespace naim::worker {

namespace {

constexpr char kLocalNode[] = "local-worker";
constexpr int kGeneration = 1;

bool JobPlaneNameValid(std::string_view name) {
  return name.size() == 35 && name.starts_with("rc-") &&
         std::all_of(name.begin() + 3, name.end(), [](char ch) {
           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
         });
}

std::filesystem::path PrivateDirectory(const WorkerConfig& config) {
  const std::filesystem::path directory(config.private_disk_path);
  if (!directory.is_absolute() || !std::filesystem::is_directory(directory) ||
      std::filesystem::is_symlink(directory) ||
      std::filesystem::path(config.status_path).parent_path() != directory ||
      std::filesystem::path(config.ready_path).parent_path() != directory) {
    throw std::runtime_error(
        "the job plane requires a private runtime directory");
  }
#ifdef __linux__
  struct statfs filesystem_info{};
  if (statfs(directory.c_str(), &filesystem_info) != 0 ||
      filesystem_info.f_type != TMPFS_MAGIC) {
    throw std::runtime_error(
        "the job plane runtime directory must be on tmpfs");
  }
#endif
  return directory;
}

DesiredState JobDesiredState(const WorkerConfig& config) {
  DesiredState state;
  state.plane_name = config.job_plane_name;
  state.plane_mode = PlaneMode::Llm;
  state.control_root = config.private_disk_path;
  state.inference.primary_infer_node = kLocalNode;
  state.inference.max_model_len = config.llama_ctx_size;
  state.inference.max_num_seqs = 1;
  state.inference.api_port = config.llama_http_port;
  state.gateway.listen_host = "127.0.0.1";
  state.gateway.listen_port = config.llama_http_port;
  state.gateway.server_name = "localhost";

  BootstrapModelSpec model;
  model.model_id = config.model_alias;
  model.local_path = config.model_path;
  model.served_model_name = config.model_alias;
  model.materialization_mode = "reference";
  state.bootstrap_model = std::move(model);

  NodeInventory node;
  node.name = kLocalNode;
  node.platform = "linux";
  node.execution_mode = HostExecutionMode::InferOnly;
  node.gpu_devices.push_back(config.gpu_device);
  state.nodes.push_back(std::move(node));

  RuntimeGpuNode gpu;
  gpu.node_name = kLocalNode;
  gpu.name = kLocalNode;
  gpu.gpu_device = config.gpu_device;
  gpu.gpu_fraction = 1.0;
  state.runtime_gpu_nodes.push_back(std::move(gpu));

  InstanceSpec infer;
  infer.name = config.instance_name;
  infer.node_name = kLocalNode;
  infer.plane_name = config.job_plane_name;
  infer.role = InstanceRole::Infer;
  infer.command = "/runtime/bin/naim-workerd";
  infer.gpu_device = config.gpu_device;
  infer.gpu_fraction = 1.0;
  state.instances.push_back(std::move(infer));
  return state;
}

}  // namespace

WorkerJobPlane::WorkerJobPlane(const WorkerConfig& config)
    : name_(config.job_plane_name) {
  if (!JobPlaneNameValid(name_)) {
    throw std::runtime_error("invalid job plane identifier");
  }
  const auto directory = PrivateDirectory(config);
  sqlite3* connection = nullptr;
  const int result =
      sqlite3_open_v2(":memory:", &connection,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
  db_.reset(connection);
  if (result != SQLITE_OK) {
    throw std::runtime_error("could not create the job plane database");
  }
  sqlite_store_schema::InitializeControllerSchema(db_.get());
  PlaneRepository planes(db_.get());
  DesiredStateRepository states(db_.get());
  {
    StoreTransaction transaction(db_.get());
    states.ReplaceDesiredState(JobDesiredState(config), kGeneration, 0,
                               DesiredStateStorageFormat::ResolvedRuntime);
    if (!planes.UpdatePlaneState(name_, "applying")) {
      throw std::runtime_error("could not apply the job plane");
    }
    transaction.Commit();
  }
  const auto applied = states.LoadDesiredState(name_);
  const auto plane = planes.LoadPlane(name_);
  if (!applied || !plane || applied->plane_name != name_ ||
      plane->state != "applying" || !applied->bootstrap_model ||
      applied->bootstrap_model->local_path != config.model_path ||
      applied->bootstrap_model->served_model_name != config.model_alias) {
    throw std::runtime_error(
        "the saved job plane differs from the requested state");
  }
  if (applied->instances.size() != 1 ||
      applied->instances.front().name != config.instance_name ||
      applied->instances.front().role != InstanceRole::Infer ||
      applied->instances.front().node_name != kLocalNode ||
      applied->instances.front().gpu_device != config.gpu_device) {
    throw std::runtime_error(
        "the saved job plane has an invalid GPU assignment");
  }
  const auto journal_path = directory / "plane-events.log";
  journal_fd_ = open(
      journal_path.c_str(),
      O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (journal_fd_ < 0) {
    throw std::runtime_error("could not create the job plane journal");
  }
  try {
    Record("applying\n");
  } catch (...) {
    close(journal_fd_);
    journal_fd_ = -1;
    throw;
  }
}

WorkerJobPlane::~WorkerJobPlane() {
  if (journal_fd_ >= 0) {
    close(journal_fd_);
  }
}

void WorkerJobPlane::MarkRunning() {
  PlaneRepository planes(db_.get());
  StoreTransaction transaction(db_.get());
  if (!planes.UpdatePlaneAppliedGeneration(name_, kGeneration) ||
      !planes.UpdatePlaneState(name_, "running")) {
    throw std::runtime_error("could not start the job plane");
  }
  const auto plane = planes.LoadPlane(name_);
  if (!plane || plane->state != "running" ||
      plane->applied_generation != kGeneration) {
    throw std::runtime_error("the job plane did not reach running state");
  }
  transaction.Commit();
  Record("running\n");
}

void WorkerJobPlane::StopAndDelete() {
  if (!db_) {
    return;
  }
  PlaneRepository planes(db_.get());
  if (!planes.UpdatePlaneState(name_, "stopped")) {
    throw std::runtime_error("could not stop the job plane");
  }
  Record("stopped\n");
  {
    StoreTransaction transaction(db_.get());
    planes.DeletePlane(name_);
    if (planes.LoadPlane(name_) ||
        DesiredStateRepository(db_.get()).LoadDesiredState(name_)) {
      throw std::runtime_error("the job plane was not deleted");
    }
    transaction.Commit();
  }
  db_.reset();
  Record("deleted\n");
}

void WorkerJobPlane::Record(std::string_view event) {
  while (!event.empty()) {
    const auto count = write(journal_fd_, event.data(), event.size());
    if (count < 0 && errno == EINTR) {
      continue;
    }
    if (count <= 0) {
      throw std::runtime_error("could not write the job plane journal");
    }
    event.remove_prefix(static_cast<std::size_t>(count));
  }
}

}  // namespace naim::worker

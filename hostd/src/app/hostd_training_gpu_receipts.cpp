#include "naim/host/app/hostd_training_gpu_lease.h"

#if defined(_WIN32)
#include <stdexcept>

namespace naim::hostd {
namespace {

[[noreturn]] void ReportUnsupportedJournal() {
  throw std::runtime_error("Training GPU receipt journals require a POSIX host.");
}

} // namespace

void PrepareTrainingGpuLaunch(const nlohmann::json &, const std::string &, int) {
  ReportUnsupportedJournal();
}

void MarkTrainingGpuLaunchRequested(const nlohmann::json &, const std::string &,
                                    int) {
  ReportUnsupportedJournal();
}

void QueueTrainingGpuReceipt(const std::filesystem::path &, const std::string &,
                             const nlohmann::json &) {
  ReportUnsupportedJournal();
}

void SendTrainingGpuReceipt(const std::filesystem::path &, const std::string &,
                            const nlohmann::json &,
                            const TrainingGpuReceiptSender &) {
  ReportUnsupportedJournal();
}

void RetryTrainingGpuReceipts(const std::filesystem::path &, const std::string &,
                              const TrainingGpuReceiptSender &) {
  // The host cannot start a managed GPU launch or create a receipt journal.
}

} // namespace naim::hostd
#else
#include "naim/security/crypto_utils.h"

#include <cerrno>
#include <exception>
#include <fcntl.h>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace naim::hostd {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

class File {
public:
  explicit File(int value) : fd(value) {
    if (fd < 0)
      throw std::runtime_error("Cannot open the private GPU receipt journal.");
  }
  ~File() { close(fd); }
  File(const File &) = delete;
  File &operator=(const File &) = delete;
  int fd;
};

void SyncDirectory(const fs::path &directory) {
  File file(
      open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (fsync(file.fd) != 0)
    throw std::runtime_error(
        "Cannot confirm the private GPU receipt directory.");
}

fs::path JournalDirectory(const fs::path &state) {
  if (!state.is_absolute() || state.lexically_normal() == state.root_path())
    throw std::runtime_error(
        "Use the configured worker state directory for GPU receipts.");
  const auto path = state / "training-gpu-receipts";
  if (fs::is_symlink(fs::symlink_status(path)))
    throw std::runtime_error(
        "The private GPU receipt directory is a symbolic link.");
  fs::create_directories(path);
  if (chmod(path.c_str(), 0700) != 0)
    throw std::runtime_error(
        "Cannot protect the private GPU receipt directory.");
  SyncDirectory(state);
  return path;
}

fs::path ReceiptPath(const fs::path &directory, const std::string &node,
                     const Json &receipt) {
  const auto lease = receipt.at("lease_id").get<std::string>();
  const int assignment = receipt.at("assignment_id").get<int>();
  if (node.empty() || lease.empty() || assignment <= 0)
    throw std::runtime_error(
        "The private GPU receipt has no assignment identity.");
  return directory / (naim::ComputeSha256Hex(node + "\n" + lease + "\n" +
                                             std::to_string(assignment)) +
                      ".json");
}

Json Read(const fs::path &path) {
  File file(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  struct stat stat{};
  if (fstat(file.fd, &stat) != 0 || !S_ISREG(stat.st_mode) ||
      stat.st_size <= 0 || stat.st_size > 65536)
    throw std::runtime_error("The private GPU receipt file is invalid.");
  std::string bytes(static_cast<std::size_t>(stat.st_size), '\0');
  std::size_t offset = 0;
  while (offset < bytes.size()) {
    const auto count =
        read(file.fd, bytes.data() + offset, bytes.size() - offset);
    if (count < 0 && errno == EINTR)
      continue;
    if (count <= 0)
      throw std::runtime_error("Cannot read the private GPU receipt file.");
    offset += static_cast<std::size_t>(count);
  }
  return Json::parse(bytes);
}

void Save(const fs::path &path, const Json &entry) {
  const auto temporary = path.string() + "." +
                         naim::ComputeSha256Hex(naim::RandomTokenBase64(16)) +
                         ".tmp";
  try {
    File file(open(temporary.c_str(),
                   O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600));
    const auto bytes = entry.dump() + "\n";
    std::size_t offset = 0;
    while (offset < bytes.size()) {
      const auto count =
          write(file.fd, bytes.data() + offset, bytes.size() - offset);
      if (count < 0 && errno == EINTR)
        continue;
      if (count <= 0)
        throw std::runtime_error("Cannot save the private GPU receipt.");
      offset += static_cast<std::size_t>(count);
    }
    if (fsync(file.fd) != 0)
      throw std::runtime_error("Cannot confirm the private GPU receipt.");
    fs::rename(temporary, path);
    SyncDirectory(path.parent_path());
  } catch (...) {
    std::error_code ignored;
    fs::remove(temporary, ignored);
    throw;
  }
}

Json UnstartedReceipt(const Json &job, const std::string &node,
                      int assignment) {
  Json receipt = {{"action", "release_unstarted"},
                  {"assignment_id", assignment},
                  {"lease_id", job.at("training_config").at("gpu_lease_id")},
                  {"gpu_ms", 0}};
  receipt["receipt_id"] = naim::ComputeSha256Hex(node + "\n" + receipt.dump());
  return receipt;
}

void Deliver(const fs::path &path, const Json &entry,
             const TrainingGpuReceiptSender &send) {
  const auto &receipt = entry.at("receipt");
  const auto lease = send(receipt).at("lease");
  if (lease.at("id") != receipt.at("lease_id") ||
      lease.at("state") != "settled" ||
      lease.at("node_name") != entry.at("node_name") ||
      lease.at("assignment_id") != receipt.at("assignment_id") ||
      lease.at("charged_gpu_ms") != receipt.at("gpu_ms") ||
      lease.at("receipt_id") != receipt.at("receipt_id"))
    throw std::runtime_error(
        "The controller did not confirm this GPU receipt.");
  fs::remove(path);
  SyncDirectory(path.parent_path());
}
} // namespace

void PrepareTrainingGpuLaunch(const Json &job, const std::string &node,
                              int assignment) {
  const auto directory = JournalDirectory(
      job.at("_training_path_context").at("state_root").get<std::string>());
  const auto receipt = UnstartedReceipt(job, node, assignment);
  const auto path = ReceiptPath(directory, node, receipt);
  const Json entry = {{"schema_version", 1},
                      {"node_name", node},
                      {"state", "prepared"},
                      {"receipt", receipt}};
  if (fs::exists(path)) {
    // A previous launch must be reconciled before another activation attempt.
    throw std::runtime_error(
        "A GPU launch record already exists for this assignment.");
  }
  Save(path, entry);
}

void MarkTrainingGpuLaunchRequested(const Json &job, const std::string &node,
                                    int assignment) {
  const auto directory = JournalDirectory(
      job.at("_training_path_context").at("state_root").get<std::string>());
  const auto receipt = UnstartedReceipt(job, node, assignment);
  const auto path = ReceiptPath(directory, node, receipt);
  auto entry = Read(path);
  if (entry.at("schema_version") != 1 || entry.at("node_name") != node ||
      entry.at("state") != "prepared" || entry.at("receipt") != receipt)
    throw std::runtime_error("The prepared GPU launch identity changed.");
  // After this durable transition, a missing container is not proof of no use.
  entry["state"] = "launch_requested";
  Save(path, entry);
}

void QueueTrainingGpuReceipt(const fs::path &state, const std::string &node,
                             const Json &receipt) {
  if (receipt.at("action") != "settle" ||
      !receipt.at("gpu_ms").is_number_integer() || receipt.at("gpu_ms") < 0 ||
      receipt.at("receipt_id").get<std::string>().empty())
    throw std::runtime_error("Queue a complete final GPU allocation receipt.");
  const auto path = ReceiptPath(JournalDirectory(state), node, receipt);
  const Json entry = {{"schema_version", 1},
                      {"node_name", node},
                      {"state", "receipt"},
                      {"receipt", receipt}};
  if (fs::exists(path)) {
    const auto previous = Read(path);
    if (previous.at("schema_version") != 1 ||
        previous.at("node_name") != node ||
        (previous.at("state") != "prepared" &&
         previous.at("state") != "launch_requested" &&
         previous.at("state") != "receipt") ||
        previous.at("receipt").at("lease_id") != receipt.at("lease_id") ||
        previous.at("receipt").at("assignment_id") !=
            receipt.at("assignment_id") ||
        (previous.at("state") == "receipt" && previous != entry))
      throw std::runtime_error(
          "The saved final GPU allocation receipt changed.");
    if (previous == entry)
      return;
  }
  Save(path, entry);
}

void SendTrainingGpuReceipt(const fs::path &state, const std::string &node,
                            const Json &receipt,
                            const TrainingGpuReceiptSender &send) {
  QueueTrainingGpuReceipt(state, node, receipt);
  const auto path = ReceiptPath(JournalDirectory(state), node, receipt);
  Deliver(path, Read(path), send);
}

void RetryTrainingGpuReceipts(const fs::path &state, const std::string &node,
                              const TrainingGpuReceiptSender &send) {
  const auto directory = JournalDirectory(state);
  std::exception_ptr failure;
  for (const auto &file : fs::directory_iterator(directory)) {
    if (file.path().extension() != ".json")
      continue;
    try {
      const auto entry = Read(file.path());
      if (entry.at("schema_version") != 1)
        throw std::runtime_error(
            "The private GPU receipt version is unsupported.");
      if (entry.at("node_name") != node)
        continue;
      const auto &receipt = entry.at("receipt");
      if (ReceiptPath(directory, node, receipt) != file.path())
        throw std::runtime_error("The private GPU receipt identity changed.");
      if (entry.at("state") == "launch_requested")
        continue;
      if (!((entry.at("state") == "prepared" &&
             receipt.at("action") == "release_unstarted" &&
             receipt.at("gpu_ms") == 0) ||
            (entry.at("state") == "receipt" &&
             receipt.at("action") == "settle")))
        throw std::runtime_error("The private GPU receipt state is invalid.");
      Deliver(file.path(), entry, send);
    } catch (...) {
      if (!failure)
        failure = std::current_exception();
    }
  }
  if (failure)
    std::rethrow_exception(failure);
}
} // namespace naim::hostd
#endif

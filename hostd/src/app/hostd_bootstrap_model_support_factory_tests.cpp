#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/host/app/hostd_bootstrap_model_support_factory.h"
#include "naim/host/backend/hostd_backend.h"
#include "naim/security/crypto_utils.h"

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

naim::DesiredState BuildBootstrapState(
  const std::string& shared_root,
  const std::string& source_model_path) {
  naim::DesiredState state;
  state.plane_name = "plane-a";
  state.control_root = "/workspace/shared/control/plane-a";
  naim::BootstrapModelSpec bootstrap_model;
  bootstrap_model.model_id = "model-a";
  bootstrap_model.materialization_mode = "reference";
  bootstrap_model.local_path = source_model_path;
  state.bootstrap_model = bootstrap_model;

  naim::NodeInventory node;
  node.name = "node-a";
  state.nodes.push_back(node);

  naim::DiskSpec disk;
  disk.name = "plane-a-shared";
  disk.plane_name = "plane-a";
  disk.node_name = "node-a";
  disk.kind = naim::DiskKind::PlaneShared;
  disk.host_path = shared_root;
  disk.container_path = "/workspace/shared";
  state.disks.push_back(disk);

  naim::InstanceSpec infer;
  infer.name = "infer-a";
  infer.role = naim::InstanceRole::Infer;
  infer.node_name = "node-a";
  state.instances.push_back(infer);
  return state;
}

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open file: " + path.string());
  }
  return std::string(
    std::istreambuf_iterator<char>(input),
    std::istreambuf_iterator<char>());
}

std::string BuildManifestCanonicalText(std::vector<nlohmann::json> files) {
  std::sort(files.begin(), files.end(), [](const nlohmann::json& lhs, const nlohmann::json& rhs) {
    const int lhs_root = lhs.value("root_index", 0);
    const int rhs_root = rhs.value("root_index", 0);
    if (lhs_root != rhs_root) {
      return lhs_root < rhs_root;
    }
    return lhs.value("relative_path", std::string{}) <
           rhs.value("relative_path", std::string{});
  });
  std::string canonical = "naim-model-manifest-v1\n";
  for (const auto& file : files) {
    canonical += "file ";
    canonical += std::to_string(file.value("root_index", 0));
    canonical += " ";
    canonical += file.value("relative_path", std::string{});
    canonical += " ";
    canonical += std::to_string(file.value("size_bytes", std::uintmax_t{0}));
    canonical += " ";
    canonical += file.value("sha256", std::string{});
    canonical += "\n";
  }
  return canonical;
}

class RelayHostdBackend final : public naim::hostd::HostdBackend {
public:
  explicit RelayHostdBackend(std::string artifact_contents)
    : artifacts_({{"/storage/models/remote.gguf", std::move(artifact_contents)}}) {}
  explicit RelayHostdBackend(std::map<std::string, std::string> artifacts)
    : artifacts_(std::move(artifacts)) {}

  std::optional<naim::HostAssignment>
  ClaimNextHostAssignment(const std::string &, bool, bool, bool) override {
    return std::nullopt;
  }

  bool TransitionClaimedHostAssignment(
    int,
    naim::HostAssignmentStatus,
    const std::string&) override {
    return true;
  }

  bool UpdateHostAssignmentProgress(
    int,
    const nlohmann::json& progress) override {
    progress_updates.push_back(progress);
    return true;
  }

  nlohmann::json RequestModelArtifactChunk(
    const std::string& requester_node_name,
    const std::string& source_node_name,
    const std::string& source_path,
    std::uintmax_t offset,
    std::uintmax_t max_bytes, int) override {
    Expect(requester_node_name == "node-a", "relay requester should be compute node");
    Expect(source_node_name == "storage-a", "relay source should be storage node");
    Expect(artifacts_.count(source_path) != 0, "relay source path should exist");
    chunk_requests_[next_assignment_id_] = Request{source_path, offset, max_bytes};
    return nlohmann::json{
                          {"status", "queued"},
                          {"assignment_id", next_assignment_id_++},
                          };
  }

  nlohmann::json LoadModelArtifactChunk(
    const std::string& requester_node_name,
    int assignment_id) override {
    Expect(requester_node_name == "node-a", "relay poll requester should be compute node");
    const auto request = chunk_requests_.at(assignment_id);
    const auto& artifact_contents = artifacts_.at(request.source_path);
    const std::uintmax_t safe_offset =
      std::min<std::uintmax_t>(request.offset, artifact_contents.size());
    const std::uintmax_t bytes_left = artifact_contents.size() - safe_offset;
    const std::uintmax_t bytes_to_read = std::min(request.max_bytes, bytes_left);
    const auto begin = artifact_contents.begin() + static_cast<std::ptrdiff_t>(safe_offset);
    const auto end = begin + static_cast<std::ptrdiff_t>(bytes_to_read);
    const std::vector<unsigned char> bytes(begin, end);
    const std::uintmax_t next_offset = safe_offset + bytes_to_read;
    return nlohmann::json{
                          {"status", "applied"},
                          {"status_message", "ok"},
                          {"progress",
                           nlohmann::json{
                             {"phase", "chunk-ready"},
                             {"offset", safe_offset},
                             {"next_offset", next_offset},
                             {"bytes_total", artifact_contents.size()},
                             {"eof", next_offset >= artifact_contents.size()},
                             {"bytes_base64", naim::EncodeBytesBase64(bytes)},
                             }},
                          };
  }

  nlohmann::json RequestModelArtifactManifest(
    const std::string& requester_node_name,
    const std::string& source_node_name,
    const std::vector<std::string>& source_paths, int) override {
    Expect(requester_node_name == "node-a", "manifest requester should be compute node");
    Expect(source_node_name == "storage-a", "manifest source should be storage node");
    manifest_requests_[next_assignment_id_] = source_paths;
    return nlohmann::json{
                          {"status", "queued"},
                          {"assignment_id", next_assignment_id_++},
                          };
  }

  nlohmann::json LoadModelArtifactManifest(
    const std::string& requester_node_name,
    int assignment_id) override {
    Expect(requester_node_name == "node-a", "manifest poll requester should be compute node");
    const auto source_paths = manifest_requests_.at(assignment_id);
    nlohmann::json roots = nlohmann::json::array();
    nlohmann::json files = nlohmann::json::array();
    std::uintmax_t total_size = 0;
    for (std::size_t root_index = 0; root_index < source_paths.size(); ++root_index) {
      const auto& source_path = source_paths[root_index];
      const auto exact = artifacts_.find(source_path);
      if (exact != artifacts_.end()) {
        roots.push_back(
          nlohmann::json{
                         {"source_path", source_path},
                         {"kind", "file"},
                         {"root_index", root_index},
                         });
        total_size += exact->second.size();
        files.push_back(
          nlohmann::json{
                         {"root_index", root_index},
                         {"source_path", source_path},
                         {"relative_path", std::filesystem::path(source_path).filename().string()},
                         {"size_bytes", exact->second.size()},
                         {"sha256", naim::ComputeSha256Hex(exact->second)},
                         });
        continue;
      }

      roots.push_back(
        nlohmann::json{
                       {"source_path", source_path},
                       {"kind", "directory"},
                       {"root_index", root_index},
                       });
      const std::string prefix = source_path + "/";
      for (const auto& [artifact_path, contents] : artifacts_) {
        if (artifact_path.rfind(prefix, 0) != 0) {
          continue;
        }
        total_size += contents.size();
        files.push_back(
          nlohmann::json{
                         {"root_index", root_index},
                         {"source_path", artifact_path},
                         {"relative_path", artifact_path.substr(prefix.size())},
                         {"size_bytes", contents.size()},
                         {"sha256", naim::ComputeSha256Hex(contents)},
                         });
      }
    }
    const std::string manifest_sha256 =
      naim::ComputeSha256Hex(BuildManifestCanonicalText(files.get<std::vector<nlohmann::json>>()));
    return nlohmann::json{
                          {"status", "applied"},
                          {"status_message", "ok"},
                          {"progress",
                           nlohmann::json{
                             {"phase", "manifest-ready"},
                             {"roots", roots},
                             {"files", files},
                             {"bytes_total", total_size},
                             {"manifest_algorithm", "naim-model-manifest-v1"},
                             {"manifest_sha256", manifest_sha256},
                             }},
                          };
  }

  nlohmann::json
  RequestFileTransferTicket(const std::string &, const std::string &,
                            const std::vector<std::string> &paths, int) override {
    if (!verification_endpoint.empty()) {
      transfer_batch_sizes.push_back(paths.size());
      if (!forced_transfer_status.empty() ||
          transfer_batch_sizes.size() == unavailable_on_transfer_request)
        return nlohmann::json{
            {"status", forced_transfer_status.empty() ? "not_available"
                                                      : forced_transfer_status},
            {"message", forced_transfer_status.empty() ||
                                forced_transfer_status == "not_available"
                            ? "Storage connection is temporarily unavailable."
                            : "Storage transfer request was refused."}};
      auto resolved = nlohmann::json::array();
      for (const auto &path : paths)
        resolved.push_back((verification_root / path).string());
      return nlohmann::json{{"status", "issued"},
                            {"ticket_id", "verification-fixture"},
                            {"source_endpoint", verification_endpoint},
                            {"source_paths", resolved}};
    }
    return nlohmann::json{{"status", "not_available"}};
  }

  nlohmann::json ValidateFileTransferTicket(
    const std::string&,
    const std::string&) override {
    return nlohmann::json{{"status", "denied"}};
  }

  nlohmann::json RequestFileUploadTicket(
    const std::string&,
    const std::string&,
    const std::string&,
    const std::string&,
    std::uintmax_t,
    bool, int) override {
    ++upload_ticket_requests;
    if (!upload_endpoint.empty()) return nlohmann::json{
        {"status", "issued"}, {"ticket_id", "upload-test"}, {"target_endpoint", upload_endpoint}};
    return nlohmann::json{{"status", "not_available"}};
  }

  nlohmann::json ValidateFileUploadTicket(
    const std::string&,
    const std::string&) override {
    return nlohmann::json{{"status", "denied"}};
  }

  void UpsertHostObservation(const naim::HostObservation&) override {}
  void UpsertHostTelemetry(const naim::HostTelemetryFrame&) override {}
  void AppendEvent(const naim::EventRecord&) override {}
  void UpsertDiskRuntimeState(const naim::DiskRuntimeState&) override {}
  std::optional<naim::DiskRuntimeState> LoadDiskRuntimeState(
    const std::string&,
    const std::string&) override {
    return std::nullopt;
  }

  std::vector<nlohmann::json> progress_updates;
  int upload_ticket_requests = 0;
  std::string upload_endpoint;
  std::string verification_endpoint;
  std::filesystem::path verification_root;
  std::vector<std::size_t> transfer_batch_sizes;
  std::size_t unavailable_on_transfer_request = 0;
  std::string forced_transfer_status;

private:
  struct Request {
    std::string source_path;
    std::uintmax_t offset = 0;
    std::uintmax_t max_bytes = 0;
  };

  std::map<std::string, std::string> artifacts_;
  int next_assignment_id_ = 1;
  std::map<int, Request> chunk_requests_;
  std::map<int, std::vector<std::string>> manifest_requests_;
};

#if !defined(_WIN32)
class ManifestPeerFixture {
public:
  explicit ManifestPeerFixture(
      std::function<nlohmann::json(const nlohmann::json &)> handler) {
    listener_ = socket(AF_INET, SOCK_STREAM, 0);
    Expect(listener_ >= 0, "manifest fixture socket did not open");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Expect(bind(listener_, reinterpret_cast<sockaddr *>(&address),
                sizeof(address)) == 0,
           "manifest fixture socket did not bind");
    socklen_t size = sizeof(address);
    getsockname(listener_, reinterpret_cast<sockaddr *>(&address), &size);
    Expect(listen(listener_, 4) == 0, "manifest fixture did not listen");
    endpoint = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    server_ = std::thread([this, handler] {
      while (!stopped_) {
        fd_set reads;
        FD_ZERO(&reads);
        FD_SET(listener_, &reads);
        timeval wait{0, 100000};
        if (select(listener_ + 1, &reads, nullptr, nullptr, &wait) <= 0)
          continue;
        const int client = accept(listener_, nullptr, nullptr);
        if (client < 0)
          continue;
        timeval timeout{3, 0};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        std::string body;
        int status = 200;
        try {
          std::string request;
          char buffer[4096];
          for (;;) {
            const auto count = recv(client, buffer, sizeof(buffer), 0);
            if (count <= 0)
              throw std::runtime_error("Incomplete manifest fixture request.");
            request.append(buffer, static_cast<std::size_t>(count));
            const auto headers = request.find("\r\n\r\n");
            const auto length = request.find("Content-Length: ");
            if (headers != std::string::npos && length != std::string::npos &&
                request.size() >=
                    headers + 4 + std::stoull(request.substr(length + 16))) {
              Expect(request.find("/peer/v1/files/manifest ") !=
                         std::string::npos,
                     "verification did not use the existing manifest route");
              body = handler(nlohmann::json::parse(request.substr(headers + 4)))
                         .dump();
              break;
            }
          }
        } catch (const std::exception &error) {
          body = nlohmann::json{{"message", error.what()}}.dump();
          status = 500;
        }
        const auto response =
            "HTTP/1.1 " + std::to_string(status) +
            " Response\r\nContent-Length: " + std::to_string(body.size()) +
            "\r\nConnection: close\r\n\r\n" + body;
#if defined(__APPLE__)
        int no_sigpipe = 1;
        setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe,
                   sizeof(no_sigpipe));
        send(client, response.data(), response.size(), 0);
#else
        send(client, response.data(), response.size(), MSG_NOSIGNAL);
#endif
        close(client);
      }
    });
  }
  ~ManifestPeerFixture() {
    stopped_ = true;
    server_.join();
    close(listener_);
  }
  std::string endpoint;

private:
  int listener_ = -1;
  std::atomic<bool> stopped_{false};
  std::thread server_;
};
#endif

}  // namespace

int hostd_bootstrap_model_support_factory_tests() {
  namespace fs = std::filesystem;

  const naim::hostd::HostdDesiredStatePathSupport path_support;
  const naim::hostd::HostdCommandSupport command_support;
  const naim::hostd::HostdFileSupport file_support;
  const naim::hostd::HostdReportingSupport reporting_support;
  const naim::HuggingFaceSettings hugging_face;
  const naim::hostd::HostdBootstrapModelSupportFactory factory(
    path_support,
    command_support,
    file_support,
    reporting_support,
    hugging_face);

  const fs::path temp_root =
    fs::temp_directory_path() /
    ("naim-hostd-bootstrap-model-support-factory-tests-" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);
  fs::create_directories(temp_root / "shared");
  fs::create_directories(temp_root / "models");

  const fs::path source_model_path = temp_root / "models" / "model.gguf";
  {
    std::ofstream output(source_model_path, std::ios::binary | std::ios::trunc);
    output << "gguf";
  }

  {
    auto support = factory.Create();
    RelayHostdBackend backend("unused");
    support.AcquireStorageArtifact("storage-a", "/storage/models/remote.gguf",
        source_model_path.string(), naim::ComputeSha256Hex("gguf"), "node-a", &backend, 76);
    Expect(backend.progress_updates.size() == 2,
           "cached input must report archive verification start and completion");
    Expect(backend.progress_updates.front().at("bytes_done") == 0 &&
               backend.progress_updates.back().at("bytes_done") == 4 &&
               backend.progress_updates.back().at("bytes_total") == 4 &&
               backend.progress_updates.back().at("phase") == "verifying-input-archive",
           "cached archive progress must report checked bytes");
    // A same-size changed archive must not pass on the strength of its progress.
    bool rejected = false;
    try {
      support.AcquireStorageArtifact("storage-a", source_model_path.string(),
          source_model_path.string(), naim::ComputeSha256Hex("bad!"), "node-a", &backend, 76);
    } catch (const std::runtime_error&) {
      rejected = true;
    }
    Expect(rejected, "an incorrect archive digest must not be accepted from cache");
  }

#if !defined(_WIN32)
  {
    using Json = nlohmann::json;
    const auto storage = temp_root / "canonical";
    fs::create_directories(storage / "training");
    std::vector<naim::hostd::TrainingStorageFile> files;
    for (int index = 0; index < 129; ++index) {
      const auto relative = "training/" + std::to_string(index) + ".bin";
      const auto contents = "checked bytes " + std::to_string(index);
      std::ofstream(storage / relative) << contents;
      files.push_back(
          {relative, naim::ComputeSha256Hex(contents), contents.size()});
    }
    std::atomic<int> corruption{0};
    std::atomic<int> verification_requests{0};
    ManifestPeerFixture peer([&](const Json &request) {
      ++verification_requests;
      Expect(request.at("ticket_id") == "verification-fixture" &&
                 request.at("defer_sha256") == false,
             "workspace verification deferred canonical hashes");
      auto measured = Json::array(), roots = Json::array();
      std::uintmax_t total = 0;
      for (const auto &path : request.at("source_paths")) {
        const fs::path file(path.get<std::string>());
        const auto size = fs::file_size(file);
        const auto index = measured.size();
        roots.push_back({{"root_index", index},
                         {"source_path", file.string()},
                         {"kind", "file"}});
        measured.push_back(
            {{"root_index", index},
             {"source_path", file.string()},
             {"relative_path", file.filename().string()},
             {"size_bytes", size},
             {"sha256", naim::ComputeFileSha256Hex(file.string())}});
        total += size;
      }
      const int mode = corruption.load();
      if (mode == 1)
        measured[0]["sha256"] = std::string(64, '0');
      if (mode == 2)
        measured[0]["size_bytes"] = 0;
      if (mode == 3)
        measured[0]["source_path"] = "/different/file";
      if (mode == 4)
        measured.erase(measured.begin());
      if (mode == 5 && measured.size() > 1)
        measured[1] = measured[0];
      return Json{
          {"status", "manifest-ready"},
          {"sha256_deferred", mode == 6},
          {"roots", roots},
          {"files", measured},
          {"bytes_total", total},
          {"manifest_sha256", naim::ComputeSha256Hex(BuildManifestCanonicalText(
                                  measured.get<std::vector<Json>>()))}};
    });
    RelayHostdBackend backend("unused");
    backend.verification_endpoint = peer.endpoint;
    backend.verification_root = storage;
    backend.unavailable_on_transfer_request = 2;
    auto support = factory.Create();
    support.VerifyStorageArtifactFiles(files, "storage-a", "node-a", &backend,
                                       78, [] { return true; });
    Expect(backend.transfer_batch_sizes ==
                   std::vector<std::size_t>({128, 1, 1}) &&
               verification_requests.load() == 2 &&
               backend.upload_ticket_requests == 0 &&
               backend.progress_updates.back().at("bytes_done") ==
                   backend.progress_updates.back().at("bytes_total"),
           "canonical verification repeated checked batches after a temporary "
           "disconnect");
    Expect(std::any_of(backend.progress_updates.begin(),
                       backend.progress_updates.end(),
                       [](const auto &progress) {
                         return progress.value("phase", std::string{}) ==
                                    "waiting-for-storage" &&
                                progress.at("bytes_done") > 0;
                       }),
           "temporary storage loss did not retain checked-byte progress");
    backend.unavailable_on_transfer_request = 0;
    const std::vector<naim::hostd::TrainingStorageFile> pair(files.begin(),
                                                             files.begin() + 2);
    for (int mode = 1; mode <= 6; ++mode) {
      corruption = mode;
      bool refused = false;
      try {
        support.VerifyStorageArtifactFiles(pair, "storage-a", "node-a",
                                           &backend, 78, [] { return true; });
      } catch (const std::runtime_error &) {
        refused = true;
      }
      Expect(refused,
             "an incomplete or changed canonical manifest was accepted");
    }
    corruption = 0;
    const auto previous = backend.transfer_batch_sizes.size();
    bool stopped = false;
    try {
      support.VerifyStorageArtifactFiles(pair, "storage-a", "node-a", &backend,
                                         78, [] { return false; });
    } catch (const std::runtime_error &) {
      stopped = true;
    }
    Expect(stopped && backend.transfer_batch_sizes.size() == previous,
           "a cancelled verification opened another transfer");
    int controls = 0;
    stopped = false;
    try {
      support.VerifyStorageArtifactFiles(pair, "storage-a", "node-a", &backend,
                                         78, [&] { return ++controls < 3; });
    } catch (const std::runtime_error &) {
      stopped = true;
    }
    Expect(stopped, "a stop after hashing became a successful verification");
    RelayHostdBackend waiting("unused");
    waiting.verification_endpoint = peer.endpoint;
    waiting.verification_root = storage;
    waiting.forced_transfer_status = "not_available";
    controls = 0;
    stopped = false;
    const auto checked_before_wait = verification_requests.load();
    try {
      support.VerifyStorageArtifactFiles(pair, "storage-a", "node-a", &waiting,
                                         78, [&] { return ++controls < 4; });
    } catch (const std::runtime_error &error) {
      stopped = std::string(error.what()).find("stopped") != std::string::npos;
    }
    Expect(
        stopped && waiting.transfer_batch_sizes.size() == 2 &&
            verification_requests.load() == checked_before_wait,
        "waiting for storage ignored cancellation or started a peer transfer");
    for (const auto &status : {"bad_request", "forbidden"}) {
      waiting.forced_transfer_status = status;
      waiting.transfer_batch_sizes.clear();
      waiting.progress_updates.clear();
      bool refused = false;
      try {
        support.VerifyStorageArtifactFiles(pair, "storage-a", "node-a",
                                           &waiting, 78, [] { return true; });
      } catch (const std::runtime_error &error) {
        refused = std::string(error.what()).find(status) != std::string::npos;
      }
      Expect(refused && waiting.transfer_batch_sizes.size() == 1 &&
                 waiting.progress_updates.empty(),
             "verification retried a permission or request failure");
    }
    // The peer hashes real sparse files. The byte bound must split a batch
    // before the count bound and also allow one file larger than the bound.
    std::vector<naim::hostd::TrainingStorageFile> large;
    for (const auto &[name, size] :
         std::vector<std::pair<std::string, std::uintmax_t>>{
             {"training/large-a.bin", 129ULL * 1024 * 1024},
             {"training/large-b.bin", 257ULL * 1024 * 1024}}) {
      std::ofstream(storage / name).close();
      fs::resize_file(storage / name, size);
      large.push_back(
          {name, naim::ComputeFileSha256Hex((storage / name).string()), size});
    }
    backend.transfer_batch_sizes.clear();
    support.VerifyStorageArtifactFiles(large, "storage-a", "node-a", &backend,
                                       78, [] { return true; });
    Expect(backend.transfer_batch_sizes == std::vector<std::size_t>({1, 1}),
           "canonical verification ignored its byte bound");
  }

  {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    Expect(listener >= 0, "upload test socket should open");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    Expect(bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0,
           "upload test socket should bind");
    socklen_t size = sizeof(address);
    getsockname(listener, reinterpret_cast<sockaddr*>(&address), &size);
    Expect(listen(listener, 4) == 0, "upload test socket should listen");
    std::exception_ptr server_error;
    std::thread server([&] {
      try {
        for (int index = 0; index < 4; ++index) {
          const int client = accept(listener, nullptr, nullptr);
          Expect(client >= 0, "upload test should accept a connection");
          std::string request;
          char buffer[4096];
          while (true) {
            const auto count = recv(client, buffer, sizeof(buffer), 0);
            Expect(count > 0, "upload test should read a complete request");
            request.append(buffer, static_cast<std::size_t>(count));
            const auto headers = request.find("\r\n\r\n");
            const auto length = request.find("Content-Length: ");
            if (headers != std::string::npos && length != std::string::npos &&
                request.size() >= headers + 4 + std::stoull(request.substr(length + 16))) break;
          }
          const bool chunk = index == 1 || index == 2;
          Expect(request.find(chunk ? "/upload-chunk " : index == 0 ? "/upload-start " : "/upload-complete ") != std::string::npos,
                 "upload should retry the same chunk before completion");
          if (chunk) {
            Expect(request.substr(request.find("\r\n\r\n") + 4) == "gguf" &&
                       request.find("X-Naim-Offset: 0") != std::string::npos,
                   "a chunk retry must preserve bytes and offset");
          }
          if (index == 0) {
            if (const char* delay = std::getenv("NAIM_TEST_PEER_UPLOAD_START_DELAY_SECONDS"))
              std::this_thread::sleep_for(std::chrono::seconds(std::stoi(delay)));
          }
          if (index == 3) {
            if (const char* delay = std::getenv("NAIM_TEST_PEER_UPLOAD_FINALIZE_DELAY_SECONDS"))
              std::this_thread::sleep_for(std::chrono::seconds(std::stoi(delay)));
          }
          const std::string body = index == 1 ? "{\"message\":\"temporary session conflict\"}" :
              index == 0 ? "{\"status\":\"ready\"}" : index == 2 ? "{\"status\":\"chunk_written\"}" : "{\"status\":\"completed\"}";
          const std::string response = "HTTP/1.1 " + std::string(index == 1 ? "500 Error" : "200 OK") +
              "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
#if defined(__APPLE__)
          int no_sigpipe = 1;
          setsockopt(client, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof(no_sigpipe));
          send(client, response.data(), response.size(), 0);
#else
          send(client, response.data(), response.size(), MSG_NOSIGNAL);
#endif
          close(client);
        }
      } catch (...) { server_error = std::current_exception(); }
      close(listener);
    });
    RelayHostdBackend backend("gguf");
    backend.upload_endpoint = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
    auto support = factory.Create();
    const bool uploaded = support.UploadStorageArtifact(source_model_path.string(), "storage", "test/model.gguf",
        "node-a", &backend, 77);
    server.join();
    if (server_error) std::rethrow_exception(server_error);
    Expect(uploaded, "upload should recover a transient chunk failure and wait for checksum completion");
  }
#endif

  {
    auto state = BuildBootstrapState((temp_root / "shared").string(), source_model_path.string());
    auto support = factory.Create();
    support.BootstrapPlaneModelIfNeeded(state, "node-a", nullptr, std::nullopt);

    const fs::path active_model_path =
      temp_root / "shared" / "control" / "plane-a" / "active-model.json";
    Expect(!fs::exists(active_model_path), "factory-created support must not write shared active metadata");
    const auto contents = support.PreparedModelSeed(state, "node-a").value();
    Expect(
      contents.find(source_model_path.string()) != std::string::npos,
      "active-model should reference configured source path");
    Expect(
      contents.find("\"model_id\": \"model-a\"") != std::string::npos,
      "active-model should contain model id");
  }

  {
    auto state = BuildBootstrapState(
      (temp_root / "app-only-without-model-disk").string(),
      "/storage/models/remote.gguf");
    state.instances.front().role = naim::InstanceRole::App;
    state.bootstrap_model->source_node_name = "storage-a";
    auto support = factory.Create();
    RelayHostdBackend backend("remote-model-data");
    support.BootstrapPlaneModelIfNeeded(state, "node-a", &backend, 81);
    Expect(
      backend.progress_updates.empty(),
      "an app-only node must not start plane model bootstrap");
    Expect(
      !fs::exists(temp_root / "app-only-without-model-disk"),
      "an app-only node must not create a model disk during bootstrap");
  }

  {
    const fs::path shared_root = temp_root / "shared-worker-reference";
    fs::create_directories(shared_root);
    auto state = BuildBootstrapState(shared_root.string(), source_model_path.string());
    state.instances.front().role = naim::InstanceRole::Worker;
    auto support = factory.Create();
    support.BootstrapPlaneModelIfNeeded(state, "node-a", nullptr, std::nullopt);
    const auto seed = support.PreparedModelSeed(state, "node-a");
    Expect(
      seed.has_value(),
      "a worker node still prepares its bootstrap model");
    const auto model = nlohmann::json::parse(*seed);
    Expect(
      model.at("model_id") == "model-a" &&
        model.at("local_model_path") == source_model_path.string(),
      "the worker seed must retain the selected model and source");
    Expect(
      !fs::exists(shared_root / "control" / "plane-a" / "active-model.json"),
      "worker bootstrap must not write the legacy shared model metadata");
  }

  {
    const fs::path shared_root = temp_root / "shared-reference-prune";
    const fs::path artifact_root = shared_root / "models" / "vllm";
    fs::create_directories(artifact_root / "old-model");
    fs::create_directories(artifact_root / "incomplete-model.partdir");
    std::ofstream(artifact_root / "old-model" / "weights.bin") << "old";
    std::ofstream(artifact_root / "incomplete-model.partdir" / "weights.part") << "partial";

    auto state = BuildBootstrapState(shared_root.string(), source_model_path.string());
    state.inference.runtime_engine = "vllm";
    auto support = factory.Create();
    support.BootstrapPlaneModelIfNeeded(state, "node-a", nullptr, std::nullopt);

    Expect(
      fs::is_empty(artifact_root),
      "external reference mode should remove unused plane-owned model artifacts");
  }

  {
    const fs::path shared_root = temp_root / "shared-reference-local";
    const fs::path artifact_root = shared_root / "models" / "vllm";
    const fs::path local_reference = artifact_root / "current-model";
    fs::create_directories(local_reference);
    fs::create_directories(artifact_root / "old-model");
    std::ofstream(local_reference / "config.json") << "{}";
    std::ofstream(artifact_root / "old-model" / "weights.bin") << "old";

    auto state = BuildBootstrapState(shared_root.string(), local_reference.string());
    state.inference.runtime_engine = "vllm";
    auto support = factory.Create();
    support.BootstrapPlaneModelIfNeeded(state, "node-a", nullptr, std::nullopt);

    Expect(
      fs::exists(local_reference / "config.json"),
      "reference mode should preserve a referenced model inside the shared disk");
    Expect(
      !fs::exists(artifact_root / "old-model"),
      "reference mode should remove only unused sibling artifacts");
  }

  {
    const fs::path shared_root = temp_root / "shared-reference-root";
    const fs::path artifact_root = shared_root / "models" / "vllm";
    fs::create_directories(artifact_root);
    std::ofstream(artifact_root / "config.json") << "{}";

    auto state = BuildBootstrapState(shared_root.string(), artifact_root.string());
    state.inference.runtime_engine = "vllm";
    auto support = factory.Create();
    support.BootstrapPlaneModelIfNeeded(state, "node-a", nullptr, std::nullopt);

    Expect(
      fs::exists(artifact_root / "config.json"),
      "reference mode should preserve an artifact-root model");
  }

  {
    fs::create_directories(temp_root / "shared-remote");
    auto state = BuildBootstrapState(
      (temp_root / "shared-remote").string(),
      "/storage/models/remote.gguf");
    state.bootstrap_model->source_node_name = "storage-a";
    auto support = factory.Create();
    RelayHostdBackend backend("remote-model-data");
    support.BootstrapPlaneModelIfNeeded(state, "node-a", &backend, 77);

    const fs::path target_model_path =
      temp_root / "shared-remote" / "models" / "gguf" / "remote.gguf";
    Expect(fs::exists(target_model_path), "relay bootstrap should create target model");
    Expect(
      ReadFile(target_model_path) == "remote-model-data",
      "relay bootstrap should preserve remote artifact contents");
    const auto contents = support.PreparedModelSeed(state, "node-a").value();
    Expect(
      contents.find(target_model_path.string()) != std::string::npos,
      "active-model should reference relayed model in shared disk");
    Expect(
      !backend.progress_updates.empty(),
      "relay bootstrap should publish assignment progress");
  }

  {
    fs::create_directories(temp_root / "shared-multipart");
    auto state = BuildBootstrapState(
      (temp_root / "shared-multipart").string(),
      "/storage/models/llama-00001-of-00002.gguf");
    state.bootstrap_model->source_node_name = "storage-a";
    state.bootstrap_model->source_paths = {
      "/storage/models/llama-00001-of-00002.gguf",
      "/storage/models/llama-00002-of-00002.gguf",
    };
    auto support = factory.Create();
    RelayHostdBackend backend(
      std::map<std::string, std::string>{
                                         {"/storage/models/llama-00001-of-00002.gguf", "part-one"},
                                         {"/storage/models/llama-00002-of-00002.gguf", "part-two"},
                                         });
    support.BootstrapPlaneModelIfNeeded(state, "node-a", &backend, 78);

    const fs::path first_part =
      temp_root / "shared-multipart" / "models" / "gguf" / "llama-00001-of-00002.gguf";
    const fs::path second_part =
      temp_root / "shared-multipart" / "models" / "gguf" / "llama-00002-of-00002.gguf";
    Expect(ReadFile(first_part) == "part-one", "relay bootstrap should write first multipart part");
    Expect(ReadFile(second_part) == "part-two", "relay bootstrap should write second multipart part");
    Expect(
      support.PreparedModelSeed(state, "node-a").value().find(first_part.string()) != std::string::npos,
      "active-model should reference first multipart part");
  }

  {
    fs::create_directories(temp_root / "shared-directory");
    auto state = BuildBootstrapState(
      (temp_root / "shared-directory").string(),
      "/storage/models/hf-qwen");
    state.bootstrap_model->source_node_name = "storage-a";
    state.bootstrap_model->source_paths = {"/storage/models/hf-qwen"};
    auto support = factory.Create();
    RelayHostdBackend backend(
      std::map<std::string, std::string>{
                                         {"/storage/models/hf-qwen/config.json", "{}"},
                                         {"/storage/models/hf-qwen/nested/tokenizer.json", "tokens"},
                                         });
    support.BootstrapPlaneModelIfNeeded(state, "node-a", &backend, 79);

    const fs::path target_root =
      temp_root / "shared-directory" / "models" / "gguf" / "hf-qwen";
    Expect(
      ReadFile(target_root / "config.json") == "{}",
      "relay bootstrap should write directory root file");
    Expect(
      ReadFile(target_root / "nested" / "tokenizer.json") == "tokens",
      "relay bootstrap should preserve directory relative paths");
    Expect(
      support.PreparedModelSeed(state, "node-a").value().find(target_root.string()) != std::string::npos,
      "active-model should reference relayed directory");
  }

  {
    fs::create_directories(temp_root / "shared-vllm-directory");
    auto state = BuildBootstrapState(
      (temp_root / "shared-vllm-directory").string(),
      "/storage/models/hf-qwen");
    state.inference.runtime_engine = "vllm";
    state.bootstrap_model->materialization_mode = "prepare_on_worker";
    state.bootstrap_model->source_node_name = "storage-a";
    state.bootstrap_model->source_paths = {"/storage/models/hf-qwen"};
    state.bootstrap_model->source_format = "model-directory";
    state.bootstrap_model->desired_output_format = "model-directory";
    state.bootstrap_model->target_filename = "hf-qwen";
    state.bootstrap_model->quantization = "fp8";
    state.bootstrap_model->writeback_enabled = true;
    state.bootstrap_model->writeback_target_node_name = "storage-a";

    const fs::path resumed_root =
      temp_root / "shared-vllm-directory" / "models" / "vllm" /
      "hf-qwen.prepare" / "hf-qwen.partdir";
    fs::create_directories(resumed_root);
    {
      std::ofstream output(resumed_root / "config.json", std::ios::binary | std::ios::trunc);
      output << "{}";
    }
    {
      std::ofstream output(
        resumed_root / "model.safetensors.part",
        std::ios::binary | std::ios::trunc);
      output << "model-";
    }

    auto support = factory.Create();
    RelayHostdBackend backend(
      std::map<std::string, std::string>{
                                         {"/storage/models/hf-qwen/config.json", "{}"},
                                         {"/storage/models/hf-qwen/model.safetensors", "model-data"},
                                         });
    support.BootstrapPlaneModelIfNeeded(state, "node-a", &backend, 80);

    const fs::path target_root =
      temp_root / "shared-vllm-directory" / "models" / "vllm" / "hf-qwen";
    Expect(
      ReadFile(target_root / "config.json") == "{}",
      "vLLM directory preparation should preserve model configuration");
    Expect(
      ReadFile(target_root / "model.safetensors") == "model-data",
      "vLLM directory preparation should resume and preserve model weights");
    Expect(
      fs::exists(target_root.string() + ".naim-prep.json"),
      "vLLM directory preparation should record a reusable directory signature");
    Expect(
      support.PreparedModelSeed(state, "node-a").value().find(target_root.string()) != std::string::npos,
      "active-model should reference the preserved vLLM model directory");
    Expect(
      backend.upload_ticket_requests == 0,
      "unchanged vLLM model directory should not be written back to source storage");
  }

  {
    fs::create_directories(temp_root / "shared-prepare-noop");
    auto state = BuildBootstrapState(
      (temp_root / "shared-prepare-noop").string(),
      source_model_path.string());
    state.bootstrap_model->materialization_mode = "prepare_on_worker";
    state.bootstrap_model->source_node_name = "storage-a";
    state.bootstrap_model->source_paths = {"/storage/models/model.gguf"};
    state.bootstrap_model->source_format = "gguf";
    state.bootstrap_model->source_quantization = "Q8_0";
    state.bootstrap_model->quantization = "Q8_0";
    state.bootstrap_model->writeback_enabled = true;
    state.bootstrap_model->writeback_target_node_name = "storage-a";
    auto support = factory.Create();
    RelayHostdBackend backend("unused");
    support.BootstrapPlaneModelIfNeeded(state, "node-a", &backend, 80);

    const bool skipped_writeback =
      std::any_of(
        backend.progress_updates.begin(),
        backend.progress_updates.end(),
        [](const nlohmann::json& progress) {
          return progress.value("phase", std::string{}) == "writeback-skipped";
        });
    Expect(
      skipped_writeback,
      "no-op prepare_on_worker should report skipped storage writeback");
    Expect(
      backend.upload_ticket_requests == 0,
      "no-op prepare_on_worker should not request an upload ticket");
  }

  {
    auto state = BuildBootstrapState((temp_root / "shared").string(), source_model_path.string());
    state.bootstrap_model.reset();
    const auto legacy = temp_root / "shared" / "control" / "plane-a" / "active-model.json";
    fs::create_directories(legacy.parent_path());
    std::ofstream(legacy) << "stored-legacy-unassigned";
    auto support = factory.Create();
    support.BootstrapPlaneModelIfNeeded(state, "node-a", nullptr, std::nullopt);

    Expect(ReadFile(legacy) == "stored-legacy-unassigned", "legacy metadata must not be deleted or admitted");
    Expect(
      !support.PreparedModelSeed(state, "node-a").has_value(),
      "factory-created support should clear the private receipt when bootstrap config is absent");
  }

  fs::remove_all(temp_root, cleanup_error);

  std::cout << "ok: hostd-bootstrap-model-support-factory-reference-mode\n";
  std::cout << "ok: hostd-bootstrap-model-support-factory-reference-prune\n";
  std::cout << "ok: hostd-bootstrap-model-support-factory-controller-relay\n";
  std::cout << "ok: hostd-bootstrap-model-support-factory-controller-relay-multipart\n";
  std::cout << "ok: hostd-bootstrap-model-support-factory-controller-relay-directory\n";
  std::cout << "ok: hostd-bootstrap-model-support-factory-preserve-vllm-directory\n";
  std::cout << "ok: hostd-bootstrap-model-support-factory-skip-redundant-writeback\n";
  std::cout << "ok: hostd-bootstrap-model-support-factory-remove-active-model\n";
  return 0;

}

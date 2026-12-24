#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "naim/host/app/hostd_bootstrap_model_support.h"
#include "naim/host/app/hostd_bootstrap_transfer_support.h"
#include "naim/security/crypto_utils.h"

#if defined(__linux__)
#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>

#include "naim/core/bounded_http_socket.h"
#include "naim/platform/posix_file_descriptor.h"
#endif

namespace {

void Expect(bool condition, const std::string& message) {
  if (!condition) {
    throw std::runtime_error(message);
  }
}

class RecordingHostdBackend : public naim::hostd::HostdBackend {
public:
  std::optional<int> updated_assignment_id;
  nlohmann::json updated_progress = nlohmann::json::object();

  std::optional<naim::HostAssignment>
  ClaimNextHostAssignment(const std::string &, bool, bool, bool) override {
    return std::nullopt;
  }

  bool TransitionClaimedHostAssignment(
    int,
    naim::HostAssignmentStatus,
    const std::string&) override {
    return false;
  }

  bool UpdateHostAssignmentProgress(
    int assignment_id,
    const nlohmann::json& progress) override {
    updated_assignment_id = assignment_id;
    updated_progress = progress;
    return true;
  }

  nlohmann::json RequestModelArtifactChunk(
    const std::string&,
    const std::string&,
    const std::string&,
    std::uintmax_t,
    std::uintmax_t, int) override {
    return nlohmann::json::object();
  }

  nlohmann::json LoadModelArtifactChunk(
    const std::string&,
    int) override {
    return nlohmann::json::object();
  }

  nlohmann::json RequestModelArtifactManifest(
    const std::string&,
    const std::string&,
    const std::vector<std::string>&, int) override {
    return nlohmann::json::object();
  }

  nlohmann::json LoadModelArtifactManifest(
    const std::string&,
    int) override {
    return nlohmann::json::object();
  }

  nlohmann::json RequestFileTransferTicket(
    const std::string&,
    const std::string&,
    const std::vector<std::string>&, int) override {
    return nlohmann::json::object();
  }

  nlohmann::json ValidateFileTransferTicket(
    const std::string&,
    const std::string&) override {
    return nlohmann::json::object();
  }

  nlohmann::json RequestFileUploadTicket(
    const std::string&,
    const std::string&,
    const std::string&,
    const std::string&,
    std::uintmax_t,
    bool, int) override {
    return nlohmann::json::object();
  }

  nlohmann::json ValidateFileUploadTicket(
    const std::string&,
    const std::string&) override {
    return nlohmann::json::object();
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
};

// The operator stops the download at the first control check.
class StoppedDownloadBackend final : public RecordingHostdBackend {
public:
  int control_checks = 0;

  bool MayContinueModelDownload(int) override {
    ++control_checks;
    return false;
  }
};

std::string ReadFile(const std::filesystem::path& path) {
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open file: " + path.string());
  }
  return std::string(
    std::istreambuf_iterator<char>(input),
    std::istreambuf_iterator<char>());
}

#if defined(__linux__)
struct PeerReply {
  std::string headers;
  std::string_view body;
  std::size_t fill_bytes = 0;
  bool expect_close = false;
  std::string_view request_path = "/peer/v1/files/batch-download";
  std::optional<std::uintmax_t> expected_offset = std::nullopt;
};

void RunPeerReplies(const std::vector<PeerReply>& replies,
                   const std::function<void(const std::string&)>& transfer) {
  using namespace std::chrono_literals;
  using naim::platform::PosixFileDescriptor;
  const PosixFileDescriptor listener(socket(AF_INET, SOCK_STREAM, 0));
  Expect(listener.Get() >= 0, "could not create the transfer test listener");
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Expect(bind(listener.Get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 &&
             listen(listener.Get(), 2) == 0,
         "could not bind the transfer test listener");
  socklen_t address_size = sizeof(address);
  Expect(getsockname(listener.Get(), reinterpret_cast<sockaddr*>(&address), &address_size) == 0,
         "could not read the transfer test port");
  const auto endpoint = "http://127.0.0.1:" + std::to_string(ntohs(address.sin_port));
  std::size_t served = 0;
  std::exception_ptr peer_error;
  std::jthread peer([&](std::stop_token stop) {
    try {
      const std::string padding(64 * 1024, 'x');
      for (const auto& reply : replies) {
        pollfd ready{listener.Get(), POLLIN, 0};
        while (!stop.stop_requested() && (ready.revents & POLLIN) == 0) {
          Expect(poll(&ready, 1, 50) >= 0, "could not poll the transfer test listener");
        }
        if (stop.stop_requested()) {
          return;
        }
        const PosixFileDescriptor connection(accept(listener.Get(), nullptr, nullptr));
        Expect(connection.Get() >= 0, "could not accept a transfer test connection");
        const timeval deadline{2, 0};
        setsockopt(connection.Get(), SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline));
        setsockopt(connection.Get(), SOL_SOCKET, SO_SNDTIMEO, &deadline, sizeof(deadline));
        const auto request = naim::core::ReadBoundedHttpRequest(
            connection.Get(),
            {.max_header_bytes = 4096, .max_request_bytes = 8192,
             .idle_timeout = 2s, .total_timeout = 2s},
            [](const std::string& received) {
              const auto end = received.find("\r\n\r\n");
              constexpr std::string_view length_header = "\r\nContent-Length: ";
              const auto length = received.find(length_header);
              return end == std::string::npos || length == std::string::npos
                         ? std::size_t{0}
                         : end + 4 + std::stoul(received.substr(length + length_header.size()));
            });
        Expect(request.status == naim::core::BoundedHttpReadStatus::complete &&
                   request.request_data.starts_with(
                       "POST " + std::string(reply.request_path) + " "),
               "the test peer did not receive the expected request");
        if (reply.expected_offset) {
          const auto body_start = request.request_data.find("\r\n\r\n") + 4;
          const auto payload = nlohmann::json::parse(request.request_data.substr(body_start));
          Expect(payload.at("offset").get<std::uintmax_t>() == *reply.expected_offset,
                 "the transfer did not resume at the expected offset");
        }
        const auto send_all = [&](std::string_view bytes) {
          while (!bytes.empty()) {
            const auto sent = send(connection.Get(), bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (sent <= 0) {
              return false;
            }
            bytes.remove_prefix(static_cast<std::size_t>(sent));
          }
          return true;
        };
        Expect(send_all(reply.headers) && send_all(reply.body),
               "could not send the transfer test response");
        std::size_t fill_bytes = reply.fill_bytes;
        while (fill_bytes > 0) {
          const auto size = std::min(padding.size(), fill_bytes);
          if (!send_all(std::string_view(padding).substr(0, size))) {
            break;
          }
          fill_bytes -= size;
        }
        if (reply.expect_close) {
          char byte = 0;
          Expect(recv(connection.Get(), &byte, 1, 0) == 0,
                 "the client waited for EOF despite a decisive Content-Length");
        }
        ++served;
      }
      shutdown(listener.Get(), SHUT_RDWR);
    } catch (...) {
      peer_error = std::current_exception();
      shutdown(listener.Get(), SHUT_RDWR);
    }
  });
  transfer(endpoint);
  peer.request_stop();
  peer.join();
  if (peer_error) {
    std::rethrow_exception(peer_error);
  }
  Expect(served == replies.size(), "the test peer did not send all expected replies");
}

std::string PeerResponseHeaders(std::size_t length) {
  return "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(length) + "\r\n\r\n";
}

void TestPeerBatchResponseLimits(
    const naim::hostd::HostdBootstrapModelSupport& support,
    const std::filesystem::path& root) {
  const auto source = root / "batch-source";
  const std::string payload = "Checked training input.";
  std::ofstream(source) << payload;
  const auto digest = naim::ComputeSha256Hex(payload);
  const auto archive =
      naim::storage::PackDownloadBatch({{source, "input", digest, payload.size()}});
  const auto run = [&](const std::string& name, const std::vector<PeerReply>& replies) {
    const auto target = root / name;
    RunPeerReplies(replies, [&](const std::string& endpoint) {
      RecordingHostdBackend backend;
      const auto allowed = [] { return true; };
      const naim::hostd::StorageDownloadGrant grant{
          [&] { return nlohmann::json{{"status", "issued"},
                                       {"ticket_id", "fixture"},
                                       {"source_endpoint", endpoint}}; },
          allowed};
      support.AcquireStorageArtifactFiles({{target, "/storage/input", digest, payload.size()}},
                                          "source", "target", &backend, std::nullopt, allowed, &grant);
    });
    Expect(ReadFile(target) == payload,
           "the batch client did not recover and verify the input after retry");
  };

  const std::string without_length = "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n";
  run("batch-limit", {
      {PeerResponseHeaders(naim::storage::kDownloadArchiveLimit + 1), {}, 0, true},
      {without_length, {}, naim::storage::kDownloadArchiveLimit + 1},
      {PeerResponseHeaders(archive.size()), archive, 0, true},
  });
  run("batch-truncated", {
      {PeerResponseHeaders(archive.size() + 1), archive},
      {without_length, archive},
  });
}

void TestPeerSingleFileResume(
    const naim::hostd::HostdBootstrapModelSupport& support,
    const std::filesystem::path& root) {
  namespace fs = std::filesystem;
  constexpr std::string_view payload = "Checked input";
  constexpr std::string_view previous = "Old data";
  constexpr std::uintmax_t chunk_size = 8;
  const auto digest = naim::ComputeSha256Hex(std::string(payload));
  const auto target = root / "single-input";
  const auto partial = fs::path(target.string() + ".part");
  const auto canonical = "naim-model-manifest-v1\nfile 0 input " +
                         std::to_string(payload.size()) + " \n";
  const auto manifest = nlohmann::json{
      {"phase", "manifest-ready"},
      {"sha256_deferred", true},
      {"manifest_sha256", naim::ComputeSha256Hex(canonical)},
      {"bytes_total", payload.size()},
      {"files", nlohmann::json::array({{{"root_index", 0},
                                        {"source_path", "/storage/input"},
                                        {"relative_path", "input"},
                                        {"size_bytes", payload.size()},
                                        {"sha256", ""}}})}}.dump();
  const PeerReply manifest_reply{
      PeerResponseHeaders(manifest.size()), manifest, 0, false, "/peer/v1/files/manifest"};
  const auto chunk = [&](std::uintmax_t offset) {
    const auto content = payload.substr(offset, chunk_size);
    auto headers = PeerResponseHeaders(content.size());
    headers.insert(headers.size() - 2,
                   "X-Naim-Chunk-Sha256: " +
                       naim::ComputeSha256Hex(std::string(content)) + "\r\n");
    return PeerReply{std::move(headers), content, 0, false, "/peer/v1/files/chunk", offset};
  };
  const auto run = [&](const std::vector<PeerReply>& replies,
                       bool stop_after_first_chunk) {
    std::string error;
    RunPeerReplies(replies, [&](const std::string& endpoint) {
      RecordingHostdBackend backend;
      const auto allowed = [&] {
        return !stop_after_first_chunk ||
               backend.updated_progress.value("phase", std::string{}) != "acquiring-model" ||
               backend.updated_progress.value("bytes_done", std::uintmax_t{0}) < chunk_size;
      };
      const naim::hostd::StorageDownloadGrant grant{
          [&] { return nlohmann::json{{"status", "issued"},
                                       {"requester_kind", "controller"},
                                       {"max_chunk_bytes", chunk_size},
                                       {"ticket_id", "fixture"},
                                       {"source_endpoint", endpoint}}; },
          allowed};
      try {
        support.AcquireStorageArtifact("source", "/storage/input", target.string(),
                                       digest, "target", &backend, 1, &grant);
      } catch (const std::runtime_error& failure) {
        error = failure.what();
      }
    });
    return error;
  };

  std::ofstream(target, std::ios::binary) << previous;
  std::ofstream(partial, std::ios::binary) << std::string(payload.size(), 'x');
  const auto rejected = run({manifest_reply}, false);
  Expect(rejected.find("checksum") != std::string::npos && ReadFile(target) == previous &&
             !fs::exists(partial),
         "a completed file with the wrong checksum replaced the previous input or blocked retry");

  const auto stopped = run({manifest_reply, chunk(0)}, true);
  Expect(stopped.find("stopped") != std::string::npos && ReadFile(target) == previous &&
             ReadFile(partial) == payload.substr(0, chunk_size),
         "stopping the transfer discarded the resume data or replaced the previous input");

  auto interrupted = chunk(chunk_size);
  interrupted.body = interrupted.body.substr(0, 2);
  const auto truncated = run({manifest_reply, interrupted}, false);
  Expect(truncated.find("content-length") != std::string::npos &&
             ReadFile(target) == previous && ReadFile(partial) == payload.substr(0, chunk_size),
         "a truncated chunk changed the previous input or the verified resume offset");

  // A previous revision with the same byte count also needs a checksum check.
  std::ofstream(target, std::ios::binary) << std::string(payload.size(), 'y');
  const auto resumed = run({manifest_reply, chunk(chunk_size)}, false);
  Expect(resumed.empty() && ReadFile(target) == payload && !fs::exists(partial),
         "a resumed transfer did not replace the previous input with the checked file");
}
#endif

}  // namespace

int hostd_bootstrap_transfer_support_tests() {
  namespace fs = std::filesystem;

  const naim::hostd::HostdCommandSupport command_support;
  const naim::hostd::HostdFileSupport file_support;
  const naim::hostd::HostdReportingSupport reporting_support;
  naim::HuggingFaceSettings hugging_face;
  const naim::hostd::HostdBootstrapTransferSupport support(
    command_support,
    file_support,
    reporting_support,
    hugging_face);

  const fs::path temp_root =
    fs::temp_directory_path() /
    ("naim-hostd-bootstrap-transfer-support-tests-" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);
  fs::create_directories(temp_root);

#if defined(__linux__)
  const naim::hostd::HostdDesiredStatePathSupport path_support;
  const naim::hostd::HostdBootstrapModelArtifactSupport artifact_support(path_support);
  const naim::hostd::HostdBootstrapActiveModelSupport active_support(artifact_support);
  const naim::hostd::HostdBootstrapModelSupport model_support(
      artifact_support, active_support, support, command_support, file_support, reporting_support);
  TestPeerBatchResponseLimits(model_support, temp_root);
  TestPeerSingleFileResume(model_support, temp_root);
#endif

  {
    const fs::path source_file = temp_root / "sha256.txt";
    {
      std::ofstream output(source_file, std::ios::binary | std::ios::trunc);
      output << "abc";
    }
    Expect(
      support.FileSizeIfExists(source_file.string()).value_or(0) == 3,
      "FileSizeIfExists should read regular file size");
    Expect(
      support.CheckFileSha256Hex(
        source_file.string(),
        "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD"),
      "CheckFileSha256Hex should compare case-insensitively");
  }

  {
    const fs::path source_root = temp_root / "source-dir";
    fs::create_directories(source_root / "nested");
    {
      std::ofstream output(source_root / "root.bin", std::ios::binary | std::ios::trunc);
      output << "1234";
    }
    {
      std::ofstream output(source_root / "nested" / "child.bin", std::ios::binary | std::ios::trunc);
      output << "567";
    }
    Expect(
      support.FileSizeIfExists(source_root.string()).value_or(0) == 7,
      "FileSizeIfExists should sum directory contents");
  }

  {
    const fs::path source_file = temp_root / "copy-source.gguf";
    const fs::path target_file = temp_root / "target" / "copy-target.gguf";
    {
      std::ofstream output(source_file, std::ios::binary | std::ios::trunc);
      output << "bootstrap-model";
    }
    RecordingHostdBackend backend;
    support.CopyFileWithProgress(
      source_file.string(),
      target_file.string(),
      &backend,
      42,
      "plane-a",
      "node-a");
    Expect(fs::exists(target_file), "CopyFileWithProgress should create target file");
    Expect(
      ReadFile(target_file) == "bootstrap-model",
      "CopyFileWithProgress should preserve file contents");
    Expect(
      backend.updated_assignment_id.has_value() && *backend.updated_assignment_id == 42,
      "CopyFileWithProgress should publish assignment progress");
    Expect(
      backend.updated_progress.at("phase").get<std::string>() == "acquiring-model",
      "CopyFileWithProgress should publish acquiring-model phase");
  }

  {
    const fs::path source_root = temp_root / "copy-source-dir";
    const fs::path target_root = temp_root / "target-dir" / "model";
    fs::create_directories(source_root / "nested");
    {
      std::ofstream output(source_root / "config.json", std::ios::binary | std::ios::trunc);
      output << "{}";
    }
    {
      std::ofstream output(source_root / "nested" / "weights.gguf", std::ios::binary | std::ios::trunc);
      output << "gguf-data";
    }
    RecordingHostdBackend backend;
    support.CopyFileWithProgress(
      source_root.string(),
      target_root.string(),
      &backend,
      7,
      "plane-a",
      "node-a",
      1,
      2,
      5,
      20);
    Expect(
      fs::exists(target_root / "config.json") && fs::exists(target_root / "nested" / "weights.gguf"),
      "CopyFileWithProgress should copy directory trees");
    Expect(
      backend.updated_progress.at("bytes_total").get<std::uintmax_t>() == 20,
      "CopyFileWithProgress should keep aggregate total");
  }

  {
    const fs::path source_file = temp_root / "download-source.gguf";
    const fs::path target_file = temp_root / "download-target" / "model.gguf";
    const fs::path part_file = target_file.string() + ".part";
    const std::string source_payload = "resumable-download-payload";
    {
      std::ofstream output(source_file, std::ios::binary | std::ios::trunc);
      output << source_payload;
    }
    fs::create_directories(target_file.parent_path());
    {
      std::ofstream output(part_file, std::ios::binary | std::ios::trunc);
      output << std::string(source_payload.size(), 'x');
    }
    RecordingHostdBackend backend;
    support.DownloadFileWithProgress(
      "file://" + source_file.string(),
      target_file.string(),
      &backend,
      8,
      "plane-a",
      "node-a");
    Expect(fs::exists(target_file), "DownloadFileWithProgress should create target file");
    Expect(
      !fs::exists(part_file),
      "DownloadFileWithProgress should clear the old partial file");
    Expect(
      ReadFile(target_file) == source_payload,
      "DownloadFileWithProgress should replace a same-size old partial file");
  }

  {
    const fs::path source_file = temp_root / "fresh-source.gguf";
    const fs::path target_file = temp_root / "download-target" / "already-present.gguf";
    {
      std::ofstream source(source_file);
      source << "fresh-model";
      std::ofstream target(target_file);
      target << "stale-model";
    }
    RecordingHostdBackend backend;
    support.DownloadFileWithProgress(
      "file://" + source_file.string(),
      target_file.string(),
      &backend,
      9,
      "plane-a",
      "node-a");
    Expect(
      ReadFile(target_file) == "fresh-model",
      "DownloadFileWithProgress should replace a same-size stale target");
  }

#if !defined(_WIN32)
  // Without an account folder, the program uses its own default folder.
  Expect(naim::HuggingFaceCliCommand({}, "/hf") ==
             std::vector<std::string>{"/usr/bin/env", "-u", "HF_HOME", "/hf"},
         "an empty account folder must not be a value");

  {
    const fs::path fake_client = temp_root / "hf";
    const fs::path client_log = temp_root / "hf-arguments.txt";
    const fs::path target_file = temp_root / "hugging-face" / "nested" / "model.safetensors";
    {
      std::ofstream output(fake_client, std::ios::binary | std::ios::trunc);
      output << "#!/bin/sh\n"
                "set -eu\n"
                "test \"$1\" = download\n"
                "repo_id=$2\n"
                "relative_path=$3\n"
                "shift 3\n"
                "local_dir=\n"
                "while [ \"$#\" -gt 0 ]; do\n"
                "  if [ \"$1\" = --local-dir ]; then local_dir=$2; shift 2; else shift; fi\n"
                "done\n"
                "mkdir -p \"$local_dir/$(dirname -- \"$relative_path\")\"\n"
                "printf xet-model > \"$local_dir/$relative_path\"\n"
                "printf '%s\\n%s\\n%s\\n' \"$repo_id\" \"$relative_path\" \"$HF_HOME\" "
                "> \"$NAIM_HF_TEST_LOG\"\n";
    }
    fs::permissions(
      fake_client,
      fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
    hugging_face = {.home = "/account", .cli = fake_client};
    setenv("NAIM_HF_TEST_LOG", client_log.c_str(), 1);

    RecordingHostdBackend backend;
    support.DownloadFileWithProgress(
      "https://huggingface.co/example/model/resolve/revision-1/nested/model.safetensors",
      target_file.string(),
      &backend,
      10,
      "model-library",
      "node-a");

    unsetenv("NAIM_HF_TEST_LOG");
    Expect(
      ReadFile(target_file) == "xet-model",
      "DownloadFileWithProgress should use the Hugging Face client for Hub URLs");
    Expect(
      ReadFile(client_log) == "example/model\nnested/model.safetensors\n/account\n",
      "Hugging Face download should preserve the repository, the relative file path and the "
      "account folder");
  }

  {
    // A stop request ends the client and its child processes. The client
    // must not keep the worker busy until the download ends.
    const fs::path fake_client = temp_root / "hf-slow";
    const fs::path child_log = temp_root / "hf-child.txt";
    const fs::path target_file = temp_root / "hugging-face" / "stopped" / "model.gguf";
    {
      std::ofstream output(fake_client, std::ios::binary | std::ios::trunc);
      output << "#!/bin/sh\n"
                "sleep 60 &\n"
                "echo $! > \"$NAIM_HF_TEST_LOG\"\n"
                "wait\n";
    }
    fs::permissions(
      fake_client,
      fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
    hugging_face.cli = fake_client;
    setenv("NAIM_HF_TEST_LOG", child_log.c_str(), 1);

    StoppedDownloadBackend backend;
    const auto started = std::chrono::steady_clock::now();
    const bool completed = support.DownloadFileWithProgress(
      "https://huggingface.co/example/model/resolve/revision-1/stopped/model.gguf",
      target_file.string(),
      &backend,
      11,
      "model-library",
      "node-a",
      0,
      1,
      0,
      std::nullopt,
      "xet",
      true);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    unsetenv("NAIM_HF_TEST_LOG");
    Expect(!completed && backend.control_checks == 1,
           "a stop request did not end the download");
    Expect(elapsed < std::chrono::seconds(20),
           "a stopped download kept the worker busy");
    const fs::path child_stat =
        fs::path("/proc") / std::to_string(std::stoi(ReadFile(child_log))) / "stat";
    bool child_running = true;
    for (int attempt = 0; attempt < 20 && child_running; ++attempt) {
      std::ifstream stat(child_stat);
      std::string pid, name, state;
      child_running = static_cast<bool>(stat >> pid >> name >> state) && state != "Z";
      if (child_running) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    Expect(!child_running, "a child process of the stopped download kept running");
  }

  {
    // The HTTP transport starts a new file and keeps the token out of the command line.
    const std::string token = "hf_transporttesttoken0123456789";
    const fs::path hf_home = temp_root / "hf-home";
    fs::create_directories(hf_home);
    {
      std::ofstream output(hf_home / "token", std::ios::binary | std::ios::trunc);
      output << token << "\n";
    }
    fs::permissions(hf_home / "token", fs::perms::owner_read | fs::perms::owner_write);
    const fs::path fake_curl = temp_root / "curl";
    const fs::path curl_log = temp_root / "curl-arguments.txt";
    const fs::path target_file = temp_root / "hugging-face" / "http" / "model.gguf";
    fs::create_directories(target_file.parent_path());
    {
      std::ofstream output(target_file.string() + ".part", std::ios::binary | std::ios::trunc);
      output << "partial-";
    }
    {
      std::ofstream output(fake_curl, std::ios::binary | std::ios::trunc);
      output << R"SH(#!/bin/sh
set -eu
for arg in "$@"; do
  if [ "$arg" = -fsSLI ]; then printf 'HTTP/1.1 200 OK\r\ncontent-length: 12\r\n\r\n'; exit 0; fi
done
printf '%s\n' "$@" > "$NAIM_CURL_TEST_LOG"
out=; header=
while [ "$#" -gt 0 ]; do
  case "$1" in
    --output) out=$2; shift 2;;
    -H) header=${2#@}; shift 2;;
    *) shift;;
  esac
done
stat -c %a "$header" > "$NAIM_CURL_TEST_LOG.mode"
cat "$header" > "$NAIM_CURL_TEST_LOG.header"
test ! -e "$out"
printf '%s' "${NAIM_CURL_TEST_BODY:-fresh-model!}" > "$out"
)SH";
    }
    fs::permissions(
      fake_curl,
      fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
    // The Hugging Face client must not run for the "http" transport.
    hugging_face.cli = temp_root / "hf";
    setenv("NAIM_CURL_PATH", fake_curl.c_str(), 1);
    setenv("NAIM_CURL_TEST_LOG", curl_log.c_str(), 1);
    hugging_face.home = hf_home;

    RecordingHostdBackend backend;
    const bool completed = support.DownloadFileWithProgress(
      "https://huggingface.co/example/model/resolve/revision-1/http/model.gguf",
      target_file.string(),
      &backend,
      12,
      "model-library",
      "node-a",
      0,
      1,
      0,
      std::nullopt,
      "http",
      true);

    setenv("NAIM_CURL_TEST_BODY", "short", 1);
    bool rejected_truncated_file = false;
    try {
      support.DownloadFileWithProgress(
        "https://huggingface.co/example/model/resolve/revision-1/http/model.gguf",
        target_file.string(),
        &backend,
        12,
        "model-library",
        "node-a",
        0,
        1,
        0,
        std::nullopt,
        "http",
        true);
    } catch (const std::runtime_error& error) {
      rejected_truncated_file =
        std::string(error.what()) == "Model download size does not match the source size.";
    }
    unsetenv("NAIM_CURL_TEST_BODY");
    unsetenv("NAIM_CURL_PATH");
    unsetenv("NAIM_CURL_TEST_LOG");
    hugging_face = {};
    const std::string arguments = ReadFile(curl_log);
    Expect(completed && ReadFile(target_file) == "fresh-model!",
           "the HTTP transport did not start a new file");
    Expect(rejected_truncated_file && ReadFile(target_file) == "fresh-model!",
           "a truncated transfer must leave the previous final file intact");
    Expect(arguments.find("--disable\n--globoff\n--proto\n=http,https,file\n"
                          "--proto-redir\n=http,https\n") == 0,
           "curl must restrict the transfer and redirect protocols");
    Expect(arguments.find("\n-C\n-\n") == std::string::npos,
           "the HTTP transport should not ask curl to continue an old partial file");
    Expect(arguments.find(token) == std::string::npos,
           "the Hugging Face token was on the curl command line");
    Expect(ReadFile(curl_log.string() + ".header") == "Authorization: Bearer " + token + "\n",
           "curl did not get the Hugging Face authorization header");
    Expect(ReadFile(curl_log.string() + ".mode") == "600\n",
           "the authorization header file was not private");
    const auto header_start = arguments.find("\n@");
    Expect(header_start != std::string::npos, "curl did not get a header file");
    const std::string header_path = arguments.substr(
      header_start + 2, arguments.find('\n', header_start + 2) - header_start - 2);
    Expect(!fs::exists(header_path), "the authorization header file stayed after the download");
  }
#endif

  fs::remove_all(temp_root, cleanup_error);

  std::cout << "ok: hostd-bootstrap-transfer-support-file-size-and-sha256\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-copy-file-progress\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-copy-directory-progress\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-stale-partial\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-stale-target\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-hugging-face-xet-download\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-stopped-download\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-http-transport\n";
  return 0;

}

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "app/hostd_bootstrap_transfer_support.h"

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
    std::uintmax_t) override {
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
    const std::vector<std::string>&) override {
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
    const std::vector<std::string>&) override {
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
    bool) override {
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

}  // namespace

int hostd_bootstrap_transfer_support_tests() {
  namespace fs = std::filesystem;

  const naim::hostd::HostdCommandSupport command_support;
  const naim::hostd::HostdFileSupport file_support;
  const naim::hostd::HostdReportingSupport reporting_support;
  const naim::hostd::HostdBootstrapTransferSupport support(
    command_support,
    file_support,
    reporting_support);

  const fs::path temp_root =
    fs::temp_directory_path() /
    ("naim-hostd-bootstrap-transfer-support-tests-" +
     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::error_code cleanup_error;
  fs::remove_all(temp_root, cleanup_error);
  fs::create_directories(temp_root);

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
      output << source_payload.substr(0, 10);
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
      "DownloadFileWithProgress should rename resumed partial file to final target");
    Expect(
      ReadFile(target_file) == source_payload,
      "DownloadFileWithProgress should resume existing partial downloads");
  }

  {
    const fs::path target_file = temp_root / "download-target" / "already-present.gguf";
    const std::string existing_payload = "already-present";
    {
      std::ofstream output(target_file, std::ios::binary | std::ios::trunc);
      output << existing_payload;
    }
    RecordingHostdBackend backend;
    support.DownloadFileWithProgress(
      "file://" + (temp_root / "missing-source.gguf").string(),
      target_file.string(),
      &backend,
      9,
      "plane-a",
      "node-a");
    Expect(
      ReadFile(target_file) == existing_payload,
      "DownloadFileWithProgress should skip already-present final targets");
    Expect(
      backend.updated_assignment_id.has_value() && *backend.updated_assignment_id == 9,
      "DownloadFileWithProgress should publish progress when reusing final target");
  }

#if !defined(_WIN32)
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
                "printf '%s\\n%s\\n' \"$repo_id\" \"$relative_path\" > \"$NAIM_HF_TEST_LOG\"\n";
    }
    fs::permissions(
      fake_client,
      fs::perms::owner_read | fs::perms::owner_write | fs::perms::owner_exec);
    setenv("NAIM_HF_CLI_PATH", fake_client.c_str(), 1);
    setenv("NAIM_HF_TEST_LOG", client_log.c_str(), 1);

    RecordingHostdBackend backend;
    support.DownloadFileWithProgress(
      "https://huggingface.co/example/model/resolve/revision-1/nested/model.safetensors",
      target_file.string(),
      &backend,
      10,
      "model-library",
      "node-a");

    unsetenv("NAIM_HF_CLI_PATH");
    unsetenv("NAIM_HF_TEST_LOG");
    Expect(
      ReadFile(target_file) == "xet-model",
      "DownloadFileWithProgress should use the Hugging Face client for Hub URLs");
    Expect(
      ReadFile(client_log) == "example/model\nnested/model.safetensors\n",
      "Hugging Face download should preserve repository and relative file path");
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
    setenv("NAIM_HF_CLI_PATH", fake_client.c_str(), 1);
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
      true);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    unsetenv("NAIM_HF_CLI_PATH");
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
#endif

  fs::remove_all(temp_root, cleanup_error);

  std::cout << "ok: hostd-bootstrap-transfer-support-file-size-and-sha256\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-copy-file-progress\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-copy-directory-progress\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-resumable-download\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-skip-existing-download\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-hugging-face-xet-download\n";
  std::cout << "ok: hostd-bootstrap-transfer-support-stopped-download\n";
  return 0;

}

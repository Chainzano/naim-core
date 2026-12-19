#include "naim/host/app/hostd_bootstrap_transfer_support.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <vector>

#include <sodium.h>
#include <sys/wait.h>
#include <unistd.h>

#include "naim/runtime/hugging_face_auth_header_file.h"
#include "naim/runtime/hugging_face_download.h"
#include "naim/security/crypto_utils.h"

namespace naim::hostd {

namespace fs = std::filesystem;

HostdBootstrapTransferSupport::HostdBootstrapTransferSupport(
    const HostdCommandSupport& command_support,
    const HostdFileSupport& file_support,
    const HostdReportingSupport& reporting_support,
    const HuggingFaceSettings& hugging_face)
    : command_support_(command_support),
      file_support_(file_support),
      reporting_support_(reporting_support),
      hugging_face_(hugging_face) {}

std::optional<std::uintmax_t> HostdBootstrapTransferSupport::FileSizeIfExists(
    const std::string& path) const {
  std::error_code error;
  if (!fs::exists(path, error) || error) {
    return std::nullopt;
  }
  if (fs::is_directory(path, error)) {
    if (error) {
      return std::nullopt;
    }
    std::uintmax_t total = 0;
    for (const auto& entry : fs::recursive_directory_iterator(path, error)) {
      if (error) {
        return std::nullopt;
      }
      if (!entry.is_regular_file(error)) {
        if (error) {
          return std::nullopt;
        }
        continue;
      }
      total += entry.file_size(error);
      if (error) {
        return std::nullopt;
      }
    }
    return total;
  }
  const auto size = fs::file_size(path, error);
  if (error) {
    return std::nullopt;
  }
  return size;
}

std::optional<std::uintmax_t> HostdBootstrapTransferSupport::ProbeContentLength(
    const std::string& source_url) const {
  // A gated or private repository answers 401 to a request without the token.
  const auto auth_header =
      naim::IsHuggingFaceResolveUrl(source_url)
          ? naim::HuggingFaceAuthHeaderFile::CreateIfTokenAvailable(hugging_face_)
          : nullptr;
  std::string header_argument;
  if (auth_header != nullptr) {
    header_argument =
        "-H " + command_support_.ShellQuote("@" + auth_header->path().string()) + " ";
  }
  const std::string output = command_support_.RunCommandCapture(
      command_support_.ShellQuote(CurlPath()) + " -fsSLI " + header_argument +
      command_support_.ShellQuote(source_url) + " 2>/dev/null || true");
  std::optional<std::uintmax_t> content_length;
  std::istringstream input(output);
  std::string line;
  while (std::getline(input, line)) {
    const std::string trimmed = command_support_.Trim(line);
    if (trimmed.empty()) {
      continue;
    }
    const auto colon = trimmed.find(':');
    if (colon == std::string::npos) {
      continue;
    }
    const std::string key =
        NormalizeLowercase(command_support_.Trim(trimmed.substr(0, colon)));
    if (key != "content-length") {
      continue;
    }
    try {
      content_length = static_cast<std::uintmax_t>(
          std::stoull(command_support_.Trim(trimmed.substr(colon + 1))));
    } catch (...) {
      content_length = std::nullopt;
    }
  }
  return content_length;
}

bool HostdBootstrapTransferSupport::CheckFileSha256Hex(
    const std::string& path,
    const std::string& expected_hex) const {
  return NormalizeLowercase(ComputeFileSha256Hex(path)) == NormalizeLowercase(expected_hex);
}

void HostdBootstrapTransferSupport::CopyFileWithProgress(
    const std::string& source_path,
    const std::string& target_path,
    HostdBackend* backend,
    const std::optional<int>& assignment_id,
    const std::string& plane_name,
    const std::string& node_name,
    std::size_t part_index,
    std::size_t part_count,
    std::uintmax_t aggregate_prefix,
    const std::optional<std::uintmax_t>& aggregate_total) const {
  if (fs::is_directory(source_path)) {
    const auto total_size = FileSizeIfExists(source_path);
    const fs::path source_root(source_path);
    const fs::path target_root(target_path);
    const fs::path temp_root = target_root.string() + ".partdir";
    fs::remove_all(temp_root);
    fs::create_directories(temp_root);
    std::uintmax_t copied = 0;
    for (const auto& entry : fs::recursive_directory_iterator(source_root)) {
      const auto relative = entry.path().lexically_relative(source_root);
      const auto temp_target = temp_root / relative;
      if (entry.is_directory()) {
        fs::create_directories(temp_target);
        continue;
      }
      if (!entry.is_regular_file()) {
        continue;
      }
      file_support_.EnsureParentDirectory(temp_target.string());
      std::ifstream input(entry.path(), std::ios::binary);
      if (!input.is_open()) {
        throw std::runtime_error(
            "failed to open bootstrap model source file: " + entry.path().string());
      }
      std::ofstream output(temp_target, std::ios::binary | std::ios::trunc);
      if (!output.is_open()) {
        throw std::runtime_error(
            "failed to open bootstrap model target file: " + temp_target.string());
      }
      std::vector<char> buffer(1024 * 1024);
      while (input.good()) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count <= 0) {
          break;
        }
        output.write(buffer.data(), count);
        copied += static_cast<std::uintmax_t>(count);
        const std::uintmax_t overall_done = aggregate_prefix + copied;
        int percent = 40;
        if (aggregate_total.has_value() && *aggregate_total > 0) {
          percent =
              20 + static_cast<int>((static_cast<double>(overall_done) / *aggregate_total) * 40.0);
        } else if (total_size.has_value() && *total_size > 0) {
          percent = 20 + static_cast<int>((static_cast<double>(copied) / *total_size) * 40.0);
        }
        PublishAssignmentProgress(
            backend,
            assignment_id,
            "acquiring-model",
            "Acquiring model",
            part_count > 1
                ? ("Copying bootstrap model part " + std::to_string(part_index + 1) + "/" +
                   std::to_string(part_count) + " into the plane shared disk.")
                : "Copying bootstrap model into the plane shared disk.",
            percent,
            plane_name,
            node_name,
            aggregate_total.has_value() ? std::optional<std::uintmax_t>(overall_done)
                                        : std::optional<std::uintmax_t>(copied),
            aggregate_total.has_value() ? aggregate_total : total_size);
      }
      output.close();
      if (!output.good()) {
        throw std::runtime_error(
            "failed to write bootstrap model target file: " + temp_target.string());
      }
    }
    fs::remove_all(target_root);
    file_support_.EnsureParentDirectory(target_root.string());
    fs::rename(temp_root, target_root);
    return;
  }

  const auto total_size = FileSizeIfExists(source_path);
  file_support_.EnsureParentDirectory(target_path);
  const std::string temp_path = target_path + ".part";
  std::ifstream input(source_path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open bootstrap model source: " + source_path);
  }
  std::ofstream output(temp_path, std::ios::binary | std::ios::trunc);
  if (!output.is_open()) {
    throw std::runtime_error("failed to open bootstrap model target: " + temp_path);
  }
  std::vector<char> buffer(1024 * 1024);
  std::uintmax_t copied = 0;
  while (input.good()) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto count = input.gcount();
    if (count <= 0) {
      break;
    }
    output.write(buffer.data(), count);
    copied += static_cast<std::uintmax_t>(count);
    const std::uintmax_t overall_done = aggregate_prefix + copied;
    int percent = 40;
    if (aggregate_total.has_value() && *aggregate_total > 0) {
      percent =
          20 + static_cast<int>((static_cast<double>(overall_done) / *aggregate_total) * 40.0);
    } else if (total_size.has_value() && *total_size > 0) {
      percent = 20 + static_cast<int>((static_cast<double>(copied) / *total_size) * 40.0);
    }
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "acquiring-model",
        "Acquiring model",
        part_count > 1
            ? ("Copying bootstrap model part " + std::to_string(part_index + 1) + "/" +
               std::to_string(part_count) + " into the plane shared disk.")
            : "Copying bootstrap model into the plane shared disk.",
        percent,
        plane_name,
        node_name,
        aggregate_total.has_value() ? std::optional<std::uintmax_t>(overall_done)
                                    : std::optional<std::uintmax_t>(copied),
        aggregate_total.has_value() ? aggregate_total : total_size);
  }
  output.close();
  if (!output.good()) {
    throw std::runtime_error("failed to write bootstrap model target: " + temp_path);
  }
  fs::rename(temp_path, target_path);
}

// The download client runs in its own process group. A stop request ends
// the client and its child processes together.
int HostdBootstrapTransferSupport::StartProcessGroup(const std::string& command) {
  const pid_t process_id = fork();
  if (process_id < 0) {
    throw std::runtime_error("failed to start the download process");
  }
  if (process_id == 0) {
    setpgid(0, 0);
    execl("/bin/sh", "sh", "-c", command.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  setpgid(process_id, process_id);
  return process_id;
}

void HostdBootstrapTransferSupport::StopProcessGroup(const int process_id) {
  kill(-process_id, SIGTERM);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  int status = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    const pid_t done = waitpid(process_id, &status, WNOHANG);
    if (done == process_id || (done < 0 && errno != EINTR)) {
      kill(-process_id, SIGKILL);
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  kill(-process_id, SIGKILL);
  while (waitpid(process_id, &status, 0) < 0 && errno == EINTR) {
  }
}

// A failed control request does not stop a long download. The next check
// asks the controller again.
bool HostdBootstrapTransferSupport::MayContinueDownload(
    HostdBackend* backend,
    const int assignment_id) {
  try {
    return backend->MayContinueModelDownload(assignment_id);
  } catch (const std::exception& error) {
    std::cerr << "hostd warning: model download control check failed: "
              << error.what() << "\n";
    return true;
  }
}

bool HostdBootstrapTransferSupport::DownloadFileWithProgress(
    const std::string& source_url,
    const std::string& target_path,
    HostdBackend* backend,
    const std::optional<int>& assignment_id,
    const std::string& plane_name,
    const std::string& node_name,
    std::size_t part_index,
    std::size_t part_count,
    std::uintmax_t aggregate_prefix,
    const std::optional<std::uintmax_t>& aggregate_total,
    const std::string& transport,
    const bool stoppable) const {
  file_support_.EnsureParentDirectory(target_path);
  const std::string temp_path = target_path + ".part";
  const auto hugging_face_plan =
      transport == naim::kHuggingFaceHttpTransport
          ? std::nullopt
          : naim::BuildHuggingFaceDownloadPlan(source_url, target_path);
  const auto hugging_face_cli =
      hugging_face_plan.has_value() ? naim::FindHuggingFaceCli(hugging_face_) : std::nullopt;
  const bool use_hugging_face =
      hugging_face_plan.has_value() && hugging_face_cli.has_value();
  const auto content_length =
      use_hugging_face ? std::nullopt : ProbeContentLength(source_url);

  if (const auto final_size = FileSizeIfExists(target_path);
      final_size.has_value() &&
      (!content_length.has_value() || *content_length == 0 || *final_size == *content_length)) {
    const std::uintmax_t overall_done = aggregate_prefix + *final_size;
    PublishAssignmentProgress(
        backend,
        assignment_id,
        "acquiring-model",
        "Acquiring model",
        part_count > 1
            ? ("Using existing bootstrap model part " + std::to_string(part_index + 1) + "/" +
               std::to_string(part_count) + " in the plane shared disk.")
            : "Using existing bootstrap model in the plane shared disk.",
        60,
        plane_name,
        node_name,
        aggregate_total.has_value() ? std::optional<std::uintmax_t>(overall_done)
                                    : std::optional<std::uintmax_t>(*final_size),
        aggregate_total.has_value() ? aggregate_total : content_length);
    return true;
  }

  if (content_length.has_value() && *content_length > 0) {
    const auto partial_size = FileSizeIfExists(temp_path).value_or(0);
    if (partial_size == *content_length) {
      fs::rename(temp_path, target_path);
      return true;
    }
    if (partial_size > *content_length) {
      fs::remove(temp_path);
    }
  }

  // The header file lives until the curl process ends. The token never
  // enters the command line.
  const auto auth_header =
      !use_hugging_face && naim::IsHuggingFaceResolveUrl(source_url)
          ? naim::HuggingFaceAuthHeaderFile::CreateIfTokenAvailable(hugging_face_)
          : nullptr;
  std::string command;
  if (use_hugging_face) {
    const auto arguments =
        naim::BuildHuggingFaceCliArguments(
            hugging_face_, *hugging_face_cli, *hugging_face_plan);
    for (const auto& argument : arguments) {
      if (!command.empty()) {
        command += " ";
      }
      command += command_support_.ShellQuote(argument);
    }
  } else {
    command = command_support_.ShellQuote(CurlPath()) +
              " -fL -C - --silent --show-error --output " +
              command_support_.ShellQuote(temp_path) + " ";
    if (auth_header != nullptr) {
      command += "-H " + command_support_.ShellQuote("@" + auth_header->path().string()) + " ";
    }
    command += command_support_.ShellQuote(source_url);
  }
  constexpr auto kControlInterval = std::chrono::seconds(5);
  const int process_id = StartProcessGroup(command);
  int wait_status = 0;
  auto next_control_check = std::chrono::steady_clock::now() + kControlInterval;
  try {
    while (true) {
      const pid_t done = waitpid(process_id, &wait_status, WNOHANG);
      if (done == process_id) {
        break;
      }
      if (done < 0 && errno != EINTR) {
        throw std::runtime_error("failed to wait for the download process");
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      if (stoppable && backend != nullptr && assignment_id.has_value() &&
          std::chrono::steady_clock::now() >= next_control_check) {
        next_control_check = std::chrono::steady_clock::now() + kControlInterval;
        if (!MayContinueDownload(backend, *assignment_id)) {
          StopProcessGroup(process_id);
          return false;
        }
      }
      const auto bytes_done =
          FileSizeIfExists(use_hugging_face ? target_path : temp_path).value_or(0);
      const std::uintmax_t overall_done = aggregate_prefix + bytes_done;
      int percent = 40;
      if (aggregate_total.has_value() && *aggregate_total > 0) {
        percent =
            20 + static_cast<int>((static_cast<double>(overall_done) / *aggregate_total) * 40.0);
      } else if (content_length.has_value() && *content_length > 0) {
        percent = 20 + static_cast<int>((static_cast<double>(bytes_done) / *content_length) * 40.0);
      }
      PublishAssignmentProgress(
          backend,
          assignment_id,
          "acquiring-model",
          "Acquiring model",
          part_count > 1
              ? ("Downloading bootstrap model part " + std::to_string(part_index + 1) + "/" +
                 std::to_string(part_count) + " into the plane shared disk.")
              : "Downloading bootstrap model into the plane shared disk.",
          percent,
          plane_name,
          node_name,
          aggregate_total.has_value() ? std::optional<std::uintmax_t>(overall_done)
                                      : std::optional<std::uintmax_t>(bytes_done),
          aggregate_total.has_value() ? aggregate_total : content_length);
    }
  } catch (...) {
    StopProcessGroup(process_id);
    throw;
  }
  if (!WIFEXITED(wait_status) || WEXITSTATUS(wait_status) != 0) {
    throw std::runtime_error("failed to download bootstrap model from " + source_url);
  }
  if (use_hugging_face) {
    if (!FileSizeIfExists(target_path).has_value()) {
      throw std::runtime_error(
          "Hugging Face client completed without the requested model artifact: " +
          source_url);
    }
    std::error_code cleanup_error;
    fs::remove(temp_path, cleanup_error);
  } else {
    fs::rename(temp_path, target_path);
  }
  return true;
}

std::string HostdBootstrapTransferSupport::CurlPath() {
  const char* configured = std::getenv("NAIM_CURL_PATH");
  return configured != nullptr && *configured != '\0' ? configured : "/usr/bin/curl";
}

std::string HostdBootstrapTransferSupport::NormalizeLowercase(std::string value) {
  std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return value;
}

std::string HostdBootstrapTransferSupport::ComputeFileSha256Hex(const std::string& path) const {
  naim::InitializeCrypto();
  std::ifstream input(path, std::ios::binary);
  if (!input.is_open()) {
    throw std::runtime_error("failed to open file for sha256: " + path);
  }
  crypto_hash_sha256_state context;
  crypto_hash_sha256_init(&context);
  std::vector<char> buffer(1024 * 1024);
  while (input.good()) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto count = input.gcount();
    if (count > 0) {
      crypto_hash_sha256_update(
          &context,
          reinterpret_cast<const unsigned char*>(buffer.data()),
          static_cast<unsigned long long>(count));
    }
  }
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256_final(&context, digest.data());
  std::ostringstream out;
  out << std::hex << std::setfill('0');
  for (unsigned char byte : digest) {
    out << std::setw(2) << static_cast<int>(byte);
  }
  return out.str();
}

void HostdBootstrapTransferSupport::PublishAssignmentProgress(
    HostdBackend* backend,
    const std::optional<int>& assignment_id,
    const std::string& phase,
    const std::string& title,
    const std::string& detail,
    int percent,
    const std::string& plane_name,
    const std::string& node_name,
    const std::optional<std::uintmax_t>& bytes_done,
    const std::optional<std::uintmax_t>& bytes_total) const {
  reporting_support_.PublishAssignmentProgress(
      backend,
      assignment_id,
      reporting_support_.BuildAssignmentProgressPayload(
          phase,
          title,
          detail,
          percent,
          plane_name,
          node_name,
          bytes_done,
          bytes_total));
}

}  // namespace naim::hostd

#include "naim/host/state_apply/hostd_training_upload.h"
#include "naim/security/crypto_utils.h"
#if defined(_WIN32)
#include <stdexcept>
namespace naim::hostd {
nlohmann::json ReceiveTrainingUpload(
    const std::string&, const std::string&, int,
    const std::function<nlohmann::json(const nlohmann::json&)>&,
    const std::function<void(const nlohmann::json&)>&) {
  throw std::runtime_error("This storage worker does not support browser file reception.");
}
}  // namespace naim::hostd
#else

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <regex>
#include <sodium.h>
#include <stdexcept>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace naim::hostd {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr std::uint64_t max_chunk_bytes = 4 * 1024 * 1024;
struct UploadStopped { Json response; };
std::string Digest(const crypto_hash_sha256_state& state) {
  auto copy = state;
  std::array<unsigned char, crypto_hash_sha256_BYTES> digest{};
  crypto_hash_sha256_final(&copy, digest.data());
  std::array<char, 2 * crypto_hash_sha256_BYTES + 1> text{};
  sodium_bin2hex(text.data(), text.size(), digest.data(), digest.size());
  return text.data();
}
struct File {
  int fd = -1;
  explicit File(const fs::path& path) {
    fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct stat info{};
    if (fd < 0 || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode)) {
      if (fd >= 0) close(fd);
      throw std::runtime_error("The upload working file must be a regular file.");
    }
  }
  ~File() { close(fd); }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
};
fs::path Directory(const std::string& storage, const std::string& id) {
  if (!std::regex_match(id, std::regex("[a-f0-9]{32}")))
    throw std::invalid_argument("Invalid upload identity.");
  const auto root = fs::canonical(storage);
  if (!root.is_absolute() || root == root.root_path())
    throw std::invalid_argument("Configure a dedicated storage directory.");
  auto path = root;
  for (const auto& part : {std::string("training"), std::string("uploads"), id}) {
    path /= part;
    if (fs::is_symlink(path)) throw std::invalid_argument("Upload directories must not contain links.");
    fs::create_directory(path);
    if (!fs::is_directory(path)) throw std::invalid_argument("The upload location is not a directory.");
  }
  fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace);
  return path;
}
}  // namespace

Json ReceiveTrainingUpload(
    const std::string& storage_root, const std::string& upload_id, int assignment_id,
    const std::function<Json(const Json&)>& exchange,
    const std::function<void(const Json&)>& progress) {
  naim::InitializeCrypto();
  const auto directory = Directory(storage_root, upload_id);
  const auto partial = directory / ".upload.part";
  const auto send = [&](Json body) {
    body["upload_id"] = upload_id;
    body["assignment_id"] = assignment_id;
    return exchange(body);
  };
  auto response = send(Json::object());
  const auto stopped = [&](const Json& value) {
    const auto state = value.at("state").get<std::string>();
    if (state == "cancelled" || state == "expired") {
      fs::remove(partial);
      return true;
    }
    return state == "paused" || state == "failed" || state == "superseded" || state == "completed";
  };
  if (stopped(response)) return response;
  const auto name = response.at("file_name").get<std::string>();
  if (name.empty() || name.front() == '.' || name.size() > 255 || name.find_first_of("/\\") != std::string::npos ||
      std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
    throw std::invalid_argument("Upload requires a plain visible file name.");
  if (response.at("relative_path") != "training/uploads/" + upload_id + "/" + name)
    throw std::invalid_argument("Upload destination differs from its checked identity.");
  const auto target = directory / name;
  const auto total = response.at("file_size_bytes").get<std::uint64_t>();
  auto offset = response.at("committed_offset").get<std::uint64_t>();
  if (!total || total > 8ULL * 1024 * 1024 * 1024 * 1024 || offset > total)
    throw std::invalid_argument("Upload size or confirmed offset is invalid.");
  if (fs::is_symlink(target)) throw std::invalid_argument("The upload target must not be a link.");
  // A final rename can precede a lost completion acknowledgement. Check the
  // retained exact file and acknowledge it again without overwriting it.
  if (fs::exists(target)) {
    if (response.at("state") != "finish" || !fs::is_regular_file(target) || fs::file_size(target) != total ||
        naim::ComputeFileSha256Hex(target.string()) != response.at("sha256").get<std::string>())
      throw std::runtime_error("A different file already occupies this upload destination.");
    fs::remove(partial);
    return send({{"state", "completed"}, {"offset", offset}, {"sha256", response.at("sha256")}});
  }
  File file(partial);
  struct stat info{};
  if (fstat(file.fd, &info) != 0 || info.st_size < 0 || std::uint64_t(info.st_size) < offset)
    throw std::runtime_error("Confirmed upload bytes are missing from storage. Create a new upload.");
  if (fs::space(directory).available < total - offset)
    throw std::runtime_error("The storage node needs more free space for the remaining upload bytes.");
  // Discard only bytes that storage wrote before a lost acknowledgement. The
  // next chunk is retransmitted and checked at the controller's durable offset.
  if (ftruncate(file.fd, static_cast<off_t>(offset)) != 0)
    throw std::runtime_error("Cannot restore the confirmed upload offset.");
  crypto_hash_sha256_state hash;
  crypto_hash_sha256_init(&hash);
  std::vector<unsigned char> buffer(1024 * 1024);
  std::uint64_t checked = 0;
  auto next_progress = std::chrono::steady_clock::now();
  while (checked < offset) {
    const auto count = pread(file.fd, buffer.data(), std::min<std::uint64_t>(buffer.size(), offset - checked), static_cast<off_t>(checked));
    if (count <= 0) throw std::runtime_error("Cannot check the retained upload prefix.");
    crypto_hash_sha256_update(&hash, buffer.data(), static_cast<unsigned long long>(count));
    checked += static_cast<std::uint64_t>(count);
    if (std::chrono::steady_clock::now() >= next_progress) {
      progress({{"phase", "checking-upload-prefix"}, {"checked_bytes", checked}, {"total_bytes", total}});
      const auto control = send({{"offset", offset}, {"metadata_only", true}});
      if (stopped(control)) return control;
      next_progress = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    }
  }
  if (Digest(hash) != response.at("committed_prefix_sha256").get<std::string>())
    throw std::runtime_error("The retained storage prefix changed. Create a new upload.");
  std::string last_chunk_sha;
  auto last_data = std::chrono::steady_clock::now();
  try {
    for (;;) {
      if (stopped(response)) return response;
      const auto state = response.at("state").get<std::string>();
      if (state == "chunk") {
        const auto bytes = naim::DecodeBytesBase64(response.at("data_base64"));
        if (bytes.empty() || bytes.size() > max_chunk_bytes || bytes.size() > total - offset ||
            response.at("offset") != offset || response.at("size_bytes") != bytes.size() ||
            naim::ComputeSha256Hex(std::string(bytes.begin(), bytes.end())) != response.at("sha256").get<std::string>())
          throw std::runtime_error("The received upload chunk changed or arrived out of order.");
        std::size_t written = 0;
        while (written < bytes.size()) {
          const auto count = pwrite(file.fd, bytes.data() + written, bytes.size() - written, static_cast<off_t>(offset + written));
          if (count <= 0) throw std::runtime_error("Cannot write the upload chunk on storage.");
          written += static_cast<std::size_t>(count);
        }
        if (fsync(file.fd) != 0) throw std::runtime_error("Cannot confirm the upload chunk on storage.");
        crypto_hash_sha256_update(&hash, bytes.data(), bytes.size());
        if (Digest(hash) != response.at("prefix_sha256").get<std::string>())
          throw std::runtime_error("The uploaded file prefix differs from the browser's file.");
        offset += bytes.size();
        last_chunk_sha = response.at("sha256");
        last_data = std::chrono::steady_clock::now();
        if (last_data >= next_progress) {
          progress({{"phase", "receiving-upload"}, {"received_bytes", offset}, {"total_bytes", total}});
          next_progress = last_data + std::chrono::seconds(1);
        }
      } else if (state == "finish") {
        if (offset != total || Digest(hash) != response.at("sha256").get<std::string>())
          throw std::runtime_error("The complete storage file does not match the browser checksum.");
        progress({{"phase", "checking-upload-file"}, {"received_bytes", offset}, {"total_bytes", total}});
        auto next_control = std::chrono::steady_clock::now();
        const auto actual = naim::ComputeFileSha256Hex(partial.string(), [&](std::uintmax_t count) {
          if (std::chrono::steady_clock::now() >= next_control) {
            progress({{"phase", "checking-upload-file"}, {"checked_bytes", count}, {"total_bytes", total}});
            const auto control = send({{"offset", offset}, {"metadata_only", true}});
            if (stopped(control)) throw UploadStopped{control};
            next_control = std::chrono::steady_clock::now() + std::chrono::seconds(1);
          }
        });
        if (actual != response.at("sha256").get<std::string>())
          throw std::runtime_error("The complete storage file changed after its last chunk.");
        if (fsync(file.fd) != 0) throw std::runtime_error("Cannot confirm the complete storage file.");
        // Atomic no-replace publication within the same directory. A concurrent
        // writer cannot cause an existing file to be overwritten.
        fs::create_hard_link(partial, target);
        fs::remove(partial);
        const int directory_fd = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (directory_fd < 0 || fsync(directory_fd) != 0) {
          if (directory_fd >= 0) close(directory_fd);
          throw std::runtime_error("Cannot confirm the saved upload directory.");
        }
        close(directory_fd);
        const auto completed = send({{"state", "completed"}, {"offset", offset}, {"sha256", actual}});
        return {{"state", completed.at("state")}, {"relative_path", response.at("relative_path")},
                {"size_bytes", total}, {"sha256", actual}};
      } else if (state != "pending") {
        throw std::runtime_error("Unsupported upload state from the controller.");
      }
      if (state == "pending") {
        if (std::chrono::steady_clock::now() - last_data > std::chrono::seconds(60))
          return send({{"state", "paused"}, {"offset", offset}, {"chunk_sha256", last_chunk_sha}});
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
      }
      response = send({{"offset", offset}, {"chunk_sha256", last_chunk_sha}});
    }
  } catch (const UploadStopped& stopped_upload) {
    return stopped_upload.response;
  } catch (const std::exception& error) {
    try { send({{"state", "failed"}, {"offset", offset}, {"chunk_sha256", last_chunk_sha}, {"error", error.what()}}); } catch (...) { }
    throw;
  }
}
}  // namespace naim::hostd

#endif

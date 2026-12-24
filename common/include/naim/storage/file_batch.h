#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace naim::storage {

struct BatchLimits {
  std::uintmax_t bytes = 256ULL * 1024 * 1024;
  std::size_t files = 4096;
  std::size_t channels = 4;
  std::size_t publications = 2;
  static BatchLimits FromEnvironment();
};
struct BatchFile {
  std::filesystem::path source;
  std::string relative_path;
  std::string sha256;
  std::uintmax_t size_bytes = 0;
};
nlohmann::json BatchManifest(const std::vector<BatchFile> &files);
void ValidateBatchManifest(const nlohmann::json &manifest);
void WriteBatchArchive(const std::vector<BatchFile> &files,
                       const std::filesystem::path &archive,
                       const std::function<void()> &check = {});
void ReadBatchArchive(const std::filesystem::path &archive,
                      const std::vector<BatchFile> &files,
                      const std::function<void()> &check = {});
// Small peer downloads use the HTTP body directly. Resumable uploads stay on disk.
inline constexpr std::size_t kDownloadFileLimit = 256;
inline constexpr std::uintmax_t kDownloadPayloadLimit = 32ULL * 1024 * 1024;
inline constexpr std::size_t kDownloadArchiveLimit = 34ULL * 1024 * 1024;
std::string PackDownloadBatch(const std::vector<BatchFile> &files);
void UnpackDownloadBatch(std::string_view body, const std::vector<BatchFile> &files,
                         const std::function<void()> &check = {});

// The caller authenticates the manifest digest and allowed destination prefix.
// Sessions and the content index survive a worker restart. Files are never
// reused on the strength of index metadata alone: bytes are checked again.
class FileBatchStore final {
public:
  explicit FileBatchStore(std::filesystem::path root);
  nlohmann::json
  Prepare(const nlohmann::json &manifest,
          const nlohmann::json &sources = nlohmann::json::array());
  nlohmann::json Write(const std::string &id, std::uintmax_t offset,
                       const std::string &bytes);
  nlohmann::json Complete(const std::string &id);
  void Cancel(const std::string &id);
  // Register measured worker outputs as hints. Reuse always checks bytes.
  void RememberSources(const std::vector<BatchFile> &files);

private:
  std::filesystem::path root_;
  std::filesystem::path Session(const std::string &id) const;
};
} // namespace naim::storage

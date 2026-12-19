#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "naim/control/interaction/interaction_service.h"

namespace naim {
class ControllerStore;
struct InteractionSessionArchivePaths;
}

namespace naim::controller {

class InteractionConversationArchiveService final {
 public:
  std::optional<InteractionValidationError> RestoreArchivedSession(
      naim::ControllerStore& store,
      const std::string& plane_name,
      const std::string& session_id,
      const std::string& owner_kind,
      const std::optional<int>& owner_user_id) const;

  void MaybeArchiveInactiveSessions(const std::string& db_path) const;

  std::optional<nlohmann::json> ReadArchivedMessages(
      naim::ControllerStore& store, const std::string& plane_name,
      const std::string& session_id, const std::string& owner_kind,
      const std::optional<int>& owner_user_id) const;

  // Removes the archive file of each session and returns the number of
  // removed files. An absent file is not an error. A session can have a file
  // without a database path, so this checks the standard path for each
  // session. It checks all paths before it removes the first file, and throws
  // if a path is not the standard path in the archive folder of the plane.
  int RemoveArchiveFiles(
      const std::string& db_path,
      const std::string& plane_name,
      const std::vector<naim::InteractionSessionArchivePaths>& sessions) const;

 private:
  // True at most one time in a minute for each database.
  static bool SweepIsDue(const std::string& db_path);

  nlohmann::json ReadArchivePayload(
      const std::string& path, const std::string& checksum) const;

  std::string UtcNowSqlTimestamp() const;

  std::string SqlTimestampBeforeSeconds(int seconds) const;

  std::filesystem::path ArchiveRootPath(const std::string& db_path) const;

  static std::string ArchiveFileName(const std::string& session_id);

  static bool IsPlainFileName(const std::string& name);

  std::string CompressStringZstd(const std::string& input) const;

  std::string DecompressStringZstd(const std::string& input) const;

  std::string ReadBinaryFile(const std::filesystem::path& path) const;

  void WriteBinaryFile(
      const std::filesystem::path& path,
      const std::string& contents) const;
};

}  // namespace naim::controller

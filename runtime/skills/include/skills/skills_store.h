#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>
#include <sqlite3.h>

namespace naim::skills {

class ApiError final : public std::exception {
 public:
  ApiError(int status, std::string code, std::string message);

  const char* what() const noexcept override;

  int status() const;
  const std::string& code() const;
  const std::string& message() const;

 private:
  int status_ = 500;
  std::string code_;
  std::string message_;
};

// The plane replica of the controller skill catalog: the skills attached to
// the plane with their bindings, the current version of each skill, the
// versions that it extends, and the package blobs of these versions. Only
// the controller sync changes the replica.
class SkillsStore final {
 public:
  explicit SkillsStore(const std::filesystem::path& db_path);
  ~SkillsStore();

  SkillsStore(const SkillsStore&) = delete;
  SkillsStore& operator=(const SkillsStore&) = delete;

  static std::string UtcNow();

  // Compact skill items: kind, usage, match_terms and version of the current
  // version, and the binding fields.
  nlohmann::json ListSkills();
  // A skill item with `current` and `chain` (full version JSON).
  nlohmann::json GetSkill(const std::string& skill_id);
  // Skills for the prompt: explicit skill_ids, then the skills bound to the
  // session. Only enabled, available instructions skills are returned.
  nlohmann::json ResolveSkills(const nlohmann::json& payload);

  bool HasPackage(const std::string& sha256);
  // Replaces the replica with the controller catalog items in one
  // transaction. `packages` are new package blobs (sha256 -> content).
  // Skills in `keep_ids` that are not in `items` stay unchanged.
  void ReplaceCatalog(const std::vector<nlohmann::json>& items,
                      const std::map<std::string, std::string>& packages,
                      const std::set<std::string>& keep_ids);

 private:
  void InitializeSchema();
  static std::vector<std::string> NormalizeStringList(
      const nlohmann::json& value,
      const std::string& field_name);
  nlohmann::json SkillFromStatementLocked(sqlite3_stmt* statement);
  std::optional<nlohmann::json> FindSkillLocked(const std::string& skill_id);
  std::optional<nlohmann::json> FindVersionLocked(const std::string& skill_id, int version);
  void SaveSkillLocked(const nlohmann::json& item);
  void SaveVersionLocked(const nlohmann::json& version);

  std::filesystem::path db_path_;
  sqlite3* db_ = nullptr;
  std::mutex mutex_;
};

}  // namespace naim::skills

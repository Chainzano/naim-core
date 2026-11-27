#pragma once

#include <sqlite3.h>

#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "naim/state/sqlite_store.h"

namespace naim {

// Canonical skills: skill records, their versions and package blobs in
// RocksDB, and the skill ID index in SQLite for plane binding foreign keys.
class SkillsFactoryRepository final {
 public:
  explicit SkillsFactoryRepository(sqlite3* db);
  ~SkillsFactoryRepository();

  SkillsFactoryRepository(const SkillsFactoryRepository&) = delete;
  SkillsFactoryRepository& operator=(const SkillsFactoryRepository&) = delete;

  void Initialize(const std::function<void()>& initialize_schema);

  // Writes the skill record, the given versions and the package blobs that
  // are not stored yet in one batch.
  void SaveSkill(const SkillsFactorySkillRecord& skill,
                 const std::vector<SkillVersionRecord>& versions,
                 const std::vector<SkillPackageBlob>& packages);
  std::optional<SkillsFactorySkillRecord> LoadSkill(const std::string& skill_id) const;
  std::vector<SkillsFactorySkillRecord> LoadSkills() const;
  std::optional<SkillVersionRecord> LoadVersion(const std::string& skill_id, int version) const;
  std::vector<SkillVersionRecord> LoadVersions(const std::string& skill_id) const;
  std::vector<SkillVersionRecord> LoadAllVersions() const;
  std::optional<SkillPackageBlob> LoadPackage(const std::string& sha256) const;
  std::vector<PlaneSkillCatalogRecord> LoadPlaneSkillCatalog(
      const std::string& plane_name, const std::vector<std::string>& skill_ids) const;
  // Deletes the skill, its versions and the package blobs that no other
  // version uses. Removes the plane bindings of the skill.
  bool DeleteSkill(const std::string& skill_id);

  void UpsertSkillsFactoryGroup(const SkillsFactoryGroupRecord& group);
  std::vector<SkillsFactoryGroupRecord> LoadSkillsFactoryGroups() const;
  bool DeleteSkillsFactoryGroup(const std::string& path);

  void UpsertPlaneSkillBinding(const PlaneSkillBindingRecord& binding);
  std::optional<PlaneSkillBindingRecord> LoadPlaneSkillBinding(const std::string& plane_name,
                                                               const std::string& skill_id) const;
  std::vector<PlaneSkillBindingRecord> LoadPlaneSkillBindings(
      const std::optional<std::string>& plane_name = std::nullopt,
      const std::optional<std::string>& skill_id = std::nullopt) const;
  bool DeletePlaneSkillBinding(const std::string& plane_name, const std::string& skill_id);
  int DeletePlaneSkillBindingsForSkill(const std::string& skill_id);

 private:
  static SkillsFactoryGroupRecord ReadSkillsFactoryGroup(sqlite3_stmt* statement);
  static PlaneSkillBindingRecord ReadPlaneSkillBinding(sqlite3_stmt* statement);

  sqlite3* db_ = nullptr;
  std::filesystem::path store_path_;
  std::filesystem::path temporary_root_;
};

}  // namespace naim

#include "skills/built_in_skill_seed.h"

#include <mutex>
#include <set>

#include <nlohmann/json.hpp>

#include "app/controller_time_support.h"
#include "skills/code_agent_common_skills.h"
#include "skills/knowledge_vault_common_skills.h"
#include "skills/mcp_common_skill.h"

namespace naim::controller {

namespace {

using nlohmann::json;

bool WrittenBySeed(const naim::SkillVersionRecord& version) {
  const auto author = json::parse(version.author_json, nullptr, false);
  if (!author.is_object()) return false;
  const auto created_in = author.value("createdIn", "");
  return created_in == "seed" || created_in == "migration";
}

}  // namespace

std::string BuiltInUsage(const std::string& description, const std::string& content) {
  if (description.empty()) return content;
  if (content.empty()) return description;
  return description + "\n\n" + content;
}

std::recursive_mutex& SkillsFactoryWriteMutex() {
  static std::recursive_mutex mutex;
  return mutex;
}

void EnsureBuiltInInstructionsSkills(naim::ControllerStore& store,
                                     const std::vector<BuiltInInstructionsSkill>& skills) {
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  for (const auto& built_in : skills) {
    const auto now = ControllerTimeSupport::UtcNowSqlTimestamp();
    auto skill = store.LoadSkillsFactorySkill(built_in.id);
    int next_version = 1;
    if (skill) {
      const auto versions = store.LoadSkillVersions(built_in.id);
      const naim::SkillVersionRecord* seeded = nullptr;
      for (const auto& version : versions) {
        if (WrittenBySeed(version)) seeded = &version;
      }
      if (seeded != nullptr && seeded->kind == "instructions" &&
          seeded->usage == built_in.usage && seeded->match_terms == built_in.match_terms) {
        continue;
      }
      next_version = versions.empty() ? 1 : versions.back().version + 1;
    } else {
      skill = naim::SkillsFactorySkillRecord{};
      skill->id = built_in.id;
      skill->created_at = now;
    }
    skill->name = built_in.name;
    skill->group_path = built_in.group_path;
    skill->current_version = next_version;
    skill->blocked_reason.clear();
    skill->updated_at = now;
    naim::SkillVersionRecord version;
    version.skill_id = built_in.id;
    version.version = next_version;
    version.kind = "instructions";
    version.usage = built_in.usage;
    version.match_terms = built_in.match_terms;
    version.author_json = json{{"createdIn", "seed"}}.dump();
    version.review_status = "approved";
    version.review_checks = {"seed"};
    version.created_at = now;
    version.reviewed_at = now;
    store.SaveSkillsFactorySkill(*skill, {version});
    if (!built_in.group_path.empty()) {
      store.UpsertSkillsFactoryGroup({built_in.group_path, "", ""});
    }
  }
}

void EnsureAllBuiltInSkills(naim::ControllerStore& store) {
  static std::set<std::string> seeded_paths;
  // The same lock as all skill writes: a second lock here could deadlock
  // with a write that builds its reply through this function.
  std::lock_guard lock(SkillsFactoryWriteMutex());
  // In-memory stores are separate databases with the same name.
  if (store.db_path() != ":memory:" && seeded_paths.contains(store.db_path())) return;
  EnsureCodeAgentCommonSkillRecords(store);
  EnsureKnowledgeVaultCommonSkillRecords(store);
  EnsureMcpCommonSkillRecord(store);
  if (store.db_path() != ":memory:") seeded_paths.insert(store.db_path());
}

}  // namespace naim::controller

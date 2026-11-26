#pragma once

#include <mutex>
#include <string>
#include <vector>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// A text skill that the controller ships: code-agent, Knowledge Vault and
// MCP skills.
struct BuiltInInstructionsSkill {
  std::string id;
  std::string name;
  std::string group_path;
  std::string usage;
  std::vector<std::string> match_terms;
};

// The usage text of a built-in skill. It is the same rule as the migration of
// format 1 records, so migrated built-in skills need no new version.
std::string BuiltInUsage(const std::string& description, const std::string& content);

// Creates each built-in skill, or adds an approved version when the built-in
// text differs from the last version that the seed or the migration wrote.
// An operator version stays current until the built-in text changes.
void EnsureBuiltInInstructionsSkills(naim::ControllerStore& store,
                                     const std::vector<BuiltInInstructionsSkill>& skills);

// Seeds all built-in skills once for each controller database in this
// process. The built-in text changes only with a new controller build.
void EnsureAllBuiltInSkills(naim::ControllerStore& store);

// Serializes all writes of skills and versions in this process: the service
// reads a record, may wait for the skill runner and then writes it again.
std::recursive_mutex& SkillsFactoryWriteMutex();

}  // namespace naim::controller

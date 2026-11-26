#pragma once

#include <optional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim::controller {

// The only copy of the input rules of skill versions. The rules that need
// other versions (the parent chain) are in SkillsFactoryService.
inline constexpr const char* kSkillRuntimePython = "3.13";
inline constexpr const char* kSkillRuntimeLibraries = "naim-skill-libs-2026.11";
inline constexpr std::size_t kProgramUsageLimit = 4096;
inline constexpr std::size_t kInstructionsUsageLimit = 65536;
inline constexpr std::size_t kPackageLimit = 1024 * 1024;
inline constexpr std::size_t kPackageFileLimit = 200;
inline constexpr int kMaxChainDepth = 4;

struct ParsedSkillVersion {
  naim::SkillVersionRecord record;
  std::optional<naim::SkillPackageBlob> package;
};

// Program skills need an ID that is also a Python module name after
// replacing '-' with '_'. Migrated text skills can keep older IDs.
bool IsProgramSkillId(const std::string& skill_id);

// Parses a version input of the HTTP API. The record gets the status draft.
// Throws std::invalid_argument with a message for the caller.
ParsedSkillVersion ParseSkillVersionInput(const nlohmann::json& payload,
                                          const std::string& skill_id,
                                          int version,
                                          const std::string& created_at);

// API JSON of a version: the design record in camel case.
nlohmann::json SkillVersionJson(const naim::SkillVersionRecord& version);

// The first non-empty line of the usage text, without a heading mark.
std::string UsageSummary(const std::string& usage);

}  // namespace naim::controller

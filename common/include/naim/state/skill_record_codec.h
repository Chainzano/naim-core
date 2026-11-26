#pragma once

#include <nlohmann/json.hpp>

#include "naim/state/sqlite_store.h"

namespace naim {

// Storage JSON of canonical skill records and versions (format 2). The
// canonical skills store and the plane migration bundle use this format.
nlohmann::json EncodeSkillRecord(const SkillsFactorySkillRecord& skill);
SkillsFactorySkillRecord DecodeSkillRecord(const nlohmann::json& data);
nlohmann::json EncodeSkillVersion(const SkillVersionRecord& version);
SkillVersionRecord DecodeSkillVersion(const nlohmann::json& data);

}  // namespace naim

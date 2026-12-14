#include "naim/state/skill_record_codec.h"

#include <cstdint>
#include <stdexcept>
#include <string>

namespace naim {

using nlohmann::json;

json EncodeSkillRecord(const SkillsFactorySkillRecord& skill) {
  return json{{"format", 2},
              {"id", skill.id},
              {"name", skill.name},
              {"group_path", skill.group_path},
              {"internal", skill.internal},
              {"current_version", skill.current_version},
              {"blocked_reason", skill.blocked_reason},
              {"created_at", skill.created_at},
              {"updated_at", skill.updated_at}};
}

SkillsFactorySkillRecord DecodeSkillRecord(const json& data) {
  if (data.at("format").get<int>() != 2) {
    throw std::runtime_error("unsupported canonical skill record format");
  }
  SkillsFactorySkillRecord skill;
  data.at("id").get_to(skill.id);
  data.at("name").get_to(skill.name);
  data.at("group_path").get_to(skill.group_path);
  data.at("internal").get_to(skill.internal);
  data.at("current_version").get_to(skill.current_version);
  data.at("blocked_reason").get_to(skill.blocked_reason);
  data.at("created_at").get_to(skill.created_at);
  data.at("updated_at").get_to(skill.updated_at);
  return skill;
}

json EncodeSkillVersion(const SkillVersionRecord& version) {
  json files = json::array();
  for (const auto& file : version.package_files) {
    files.push_back({{"path", file.path}, {"sha256", file.sha256}, {"size", file.size}});
  }
  json extends = nullptr;
  if (version.extends) {
    extends = {{"skill_id", version.extends->skill_id},
               {"version", version.extends->version}};
  }
  json encoded{{"format", 2},
              {"skill_id", version.skill_id},
              {"version", version.version},
              {"kind", version.kind},
              {"usage", version.usage},
              {"extends", extends},
              {"entrypoint", version.entrypoint},
              {"runtime_json", version.runtime_json},
              {"input_schema_json", version.input_schema_json},
              {"output_schema_json", version.output_schema_json},
              {"effects", version.effects},
              {"limits_json", version.limits_json},
              {"package_files", files},
              {"package_sha256", version.package_sha256},
              {"tests_json", version.tests_json},
              {"author_json", version.author_json},
              {"review_status", version.review_status},
              {"review_checks", version.review_checks},
              {"review_reason", version.review_reason},
              {"review_problems_json", version.review_problems_json},
              {"created_at", version.created_at},
              {"reviewed_at", version.reviewed_at}};
  // A version stored before the field keeps the same encoding, so that a
  // review of it does not change its content.
  if (version.ctx_groups) encoded["ctx_groups"] = *version.ctx_groups;
  if (version.egress_json != "[]") encoded["egress_json"] = version.egress_json;
  return encoded;
}

SkillVersionRecord DecodeSkillVersion(const json& data) {
  if (data.at("format").get<int>() != 2) {
    throw std::runtime_error("unsupported canonical skill version format");
  }
  SkillVersionRecord version;
  data.at("skill_id").get_to(version.skill_id);
  data.at("version").get_to(version.version);
  data.at("kind").get_to(version.kind);
  data.at("usage").get_to(version.usage);
  if (!data.at("extends").is_null()) {
    version.extends = SkillVersionRef{data.at("extends").at("skill_id").get<std::string>(),
                                      data.at("extends").at("version").get<int>()};
  }
  data.at("entrypoint").get_to(version.entrypoint);
  data.at("runtime_json").get_to(version.runtime_json);
  data.at("input_schema_json").get_to(version.input_schema_json);
  data.at("output_schema_json").get_to(version.output_schema_json);
  data.at("effects").get_to(version.effects);
  if (data.contains("ctx_groups")) {
    version.ctx_groups = data.at("ctx_groups").get<std::vector<std::string>>();
  }
  data.at("limits_json").get_to(version.limits_json);
  if (data.contains("egress_json")) data.at("egress_json").get_to(version.egress_json);
  for (const auto& file : data.at("package_files")) {
    version.package_files.push_back({file.at("path").get<std::string>(),
                                     file.at("sha256").get<std::string>(),
                                     file.at("size").get<std::int64_t>()});
  }
  data.at("package_sha256").get_to(version.package_sha256);
  data.at("tests_json").get_to(version.tests_json);
  data.at("author_json").get_to(version.author_json);
  data.at("review_status").get_to(version.review_status);
  data.at("review_checks").get_to(version.review_checks);
  data.at("review_reason").get_to(version.review_reason);
  data.at("review_problems_json").get_to(version.review_problems_json);
  data.at("created_at").get_to(version.created_at);
  data.at("reviewed_at").get_to(version.reviewed_at);
  return version;
}

}  // namespace naim

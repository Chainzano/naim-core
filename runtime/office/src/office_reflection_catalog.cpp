#include "naim/runtime/office/office_reflection_catalog.h"

namespace naim::office {

using nlohmann::json;

json OfficeReflectionCatalog::Object(json properties, json required) {
  return {{"type", "object"},
          {"properties", std::move(properties)},
          {"required", std::move(required)},
          {"additionalProperties", false}};
}

bool OfficeReflectionCatalog::IsOfficeTool(const std::string& tool) {
  return tool.starts_with(kToolPrefix);
}

OfficeConfig::Tool OfficeReflectionCatalog::ResultPartTool() {
  return OfficeConfig::Tool{
      kResultPartTool, "read",
      "Reads a part of a long result of an earlier action of this task. Give the action id and "
      "the offset (`next_offset` of the shown part). The answer has the text of the part and "
      "`next_offset` when more text follows.",
      Object({{"action_id", {{"type", "string"}, {"minLength", 1}}},
              {"offset", {{"type", "integer"}, {"minimum", 0}}}},
             {"action_id"}),
      "normal", ""};
}

std::vector<OfficeConfig::Tool> OfficeReflectionCatalog::Tools(bool knowledge, bool skills) {
  std::vector<OfficeConfig::Tool> tools;
  const auto add = [&](const char* name, const char* effect, const char* description,
                       json parameters, const char* room) {
    tools.push_back(OfficeConfig::Tool{name, effect, description, std::move(parameters), "normal",
                                       room});
  };
  const json block_id = {{"type", "string"}, {"minLength", 1}};
  if (knowledge) {
    add("naim_knowledge_scan", "read",
        "Lists a page of Knowledge Vault records of this plane: block_id, title, type, the "
        "number of relations and the catalog flag, and the records without relations or "
        "without catalog hints. Without `after` the scan continues where the last scan "
        "of the office stopped. A scan reads up to 10 pages and stops at the first page "
        "with records to change. `next` is the cursor of the next page; `done` is true at "
        "the end of the vault.",
        Object({{"after", {{"type", "string"}}},
                {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 50}}}}),
        kKnowledgeRoom);
    add("naim_knowledge_read", "read",
        "Reads one record: title, type, tags, a part of the body and up to 30 relations.",
        Object({{"block_id", block_id}}, {"block_id"}), kKnowledgeRoom);
    add("naim_knowledge_search", "read",
        "Finds records of this plane that match a text query.",
        Object({{"query", {{"type", "string"}, {"minLength", 1}}},
                {"limit", {{"type", "integer"}, {"minimum", 1}, {"maximum", 10}}}},
               {"query"}),
        kKnowledgeRoom);
    add("naim_knowledge_link", "knowledge_write",
        "Adds a relation between two records. `type` is a short lowercase word, for example "
        "related, part_of, depends_on, describes or same_as. The tool does not change the "
        "records and skips a relation that exists.",
        Object({{"from_block_id", block_id},
                {"to_block_id", block_id},
                {"type", {{"type", "string"}, {"pattern", "^[a-z][a-z0-9_]{0,31}$"}}},
                {"confidence", {{"type", "number"}, {"minimum", 0}, {"maximum", 1}}}},
               {"from_block_id", "to_block_id"}),
        kKnowledgeRoom);
    add("naim_knowledge_index", "knowledge_write",
        "Writes the catalog hints of a record: 1 to 12 short words or phrases that a search "
        "for the record uses. A new call replaces the hints of the record. The tool does not "
        "change the record.",
        Object({{"block_id", block_id},
                {"hints",
                 {{"type", "array"},
                  {"minItems", 1},
                  {"maxItems", 12},
                  {"items", {{"type", "string"}, {"minLength", 1}, {"maxLength", 64}}}}}},
               {"block_id", "hints"}),
        kKnowledgeRoom);
  }
  if (skills) {
    add("naim_skill_list", "read",
        "Lists the skills of this plane: kind, version, summary, state, the result of the "
        "last 20 runs, and if the office can change the skill.",
        Object(json::object()), kSkillsRoom);
    add("naim_skill_inspect", "read",
        "Reads one skill: usage text, input schema, effects, package files with the code, "
        "the last runs with their errors, and the last fix jobs.",
        Object({{"skill_id", {{"type", "string"}, {"minLength", 1}}}}, {"skill_id"}),
        kSkillsRoom);
    add("naim_skill_fix", "internal",
        "Starts a fix of a skill that a model of this plane made. Give the defect with its "
        "evidence in `findings` and the required change in `change`. A background job of "
        "SkillsFactory makes the new version, adds a test for the defect and checks it before "
        "use. The result comes when the job ends: status approved, rejected or failed.",
        Object({{"skill_id", {{"type", "string"}, {"minLength", 1}}},
                {"findings", {{"type", "string"}, {"minLength", 1}, {"maxLength", 4000}}},
                {"change", {{"type", "string"}, {"minLength", 1}, {"maxLength", 3000}}}},
               {"skill_id", "findings", "change"}),
        kSkillsRoom);
  }
  return tools;
}

std::vector<OfficeConfig::Role> OfficeReflectionCatalog::Roles(bool knowledge, bool skills) {
  std::vector<OfficeConfig::Role> roles;
  if (knowledge) {
    roles.push_back(
        {kKnowledgeRole,
         "You keep the Knowledge Vault of the plane in order. You change only service fields: "
         "relations between records and catalog hints. You never change the content of a "
         "record. Find records without relations or without catalog hints. Read each record, "
         "search for records on the same subject, then add relations with a correct type and "
         "catalog hints that describe the record. Add a relation only when the records are "
         "really connected. Report what you changed and what you left and why.",
         {"naim_knowledge_scan", "naim_knowledge_read", "naim_knowledge_search",
          "naim_knowledge_link", "naim_knowledge_index"},
         OfficeConfig::kLowestRolePriority,
         0});
  }
  if (skills) {
    roles.push_back(
        {kSkillsRole,
         "You check the skills of the plane in SkillsFactory. Compare the code, the usage "
         "text, the input schema and the recent runs of each skill with the purpose of the "
         "skill. Find errors, failed runs, and differences between the description and the "
         "code. For a skill that you can change, start a fix with the defect, its evidence "
         "and the required change, and check the result of the fix job. For a skill that you "
         "cannot change, report the defect with its evidence. Report what you found, what "
         "you changed, and the result of each fix.",
         {"naim_skill_list", "naim_skill_inspect", "naim_skill_fix"},
         OfficeConfig::kLowestRolePriority,
         0});
  }
  return roles;
}

std::string OfficeReflectionCatalog::WorkRoom(const std::string& role) {
  if (role == kKnowledgeRole) {
    return kKnowledgeRoom;
  }
  if (role == kSkillsRole) {
    return kSkillsRoom;
  }
  return "infer";
}

}  // namespace naim::office

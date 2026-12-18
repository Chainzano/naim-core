#include "naim/runtime/office/office_reflection.h"

#include "naim/runtime/office/office_reflection_catalog.h"

namespace naim::office {

using nlohmann::json;

OfficeReflection::OfficeReflection(OfficeStore& store, const OfficeConfig& config)
    : store_(store), config_(config), started_at_(OfficeStore::NowMs()) {}

json OfficeReflection::Task(const std::string& key, const std::string& title,
                            const std::string& goal, const std::string& acceptance,
                            const std::string& role) {
  return {{"key", key},
          {"title", title},
          {"goal", goal},
          {"acceptance", acceptance},
          {"role", role},
          {"depends_on", json::array()}};
}

void OfficeReflection::CancelStaleGoal(const std::string& origin) {
  const auto last = store_.LastGoalOfOrigin(origin);
  if (last && IsOpen(*last) &&
      OfficeStore::NowMs() - last->at("created_at").get<std::int64_t>() > kMaxGoalAgeMs) {
    store_.CancelGoal(last->at("id").get<std::string>(), "expired");
  }
}

bool OfficeReflection::IsOpen(const json& goal) {
  const auto state = goal.at("state").get<std::string>();
  return state != "done" && state != "failed" && state != "cancelled";
}

bool OfficeReflection::Due(const std::string& origin, int interval_seconds) const {
  const auto now = OfficeStore::NowMs();
  const auto last = store_.LastGoalOfOrigin(origin);
  if (!last) {
    return now - started_at_ >= kFirstDelayMs;
  }
  return !IsOpen(*last) && now - last->at("created_at").get<std::int64_t>() >=
                               static_cast<std::int64_t>(interval_seconds) * 1000;
}

bool OfficeReflection::CreateIfDue(const std::string& origin, int interval_seconds,
                                   const std::string& text, const json& task) {
  CancelStaleGoal(origin);
  if (!Due(origin, interval_seconds)) {
    return false;
  }
  const auto limits = config_.limits.WithOverrides(store_.LimitOverrides());
  if (limits.max_open_goals > 0 && store_.OpenGoals() >= limits.max_open_goals) {
    return false;
  }
  store_.CreateGoal(text, origin, nullptr, json::array({task}));
  return true;
}

int OfficeReflection::Tick() {
  const auto& reflection = config_.reflection;
  int created = 0;
  if (reflection.knowledge &&
      CreateIfDue(
          OfficeReflectionCatalog::kKnowledgeOrigin, reflection.knowledge_interval_seconds,
          "Reflection: check the structure of the Knowledge Vault of the plane.",
          Task("curate", "Put the Knowledge Vault in order",
               "Scan the next page of records with naim_knowledge_scan without `after`. For "
               "each record without relations or without catalog hints: read it, search for "
               "records on the same subject, add the correct relations and catalog hints that "
               "describe the record. Do not change the content of a record.",
               "Each record of the page without relations or catalog hints has correct "
               "relations and catalog hints, or the result says why it has none. The result "
               "lists each change.",
               OfficeReflectionCatalog::kKnowledgeRole))) {
    ++created;
  }
  if (reflection.skills &&
      CreateIfDue(
          OfficeReflectionCatalog::kSkillsOrigin, reflection.skills_interval_seconds,
          "Reflection: check the skills of the plane.",
          Task("audit", "Check the skills of the plane",
               "List the skills with naim_skill_list. Check first the skills with failed runs, "
               "then up to 3 other skills. Inspect each skill: compare its code, usage text and "
               "input schema with its purpose, and read the errors of its runs. For a defect in "
               "a skill that you can change, start a fix with naim_skill_fix and wait for its "
               "result. Report the other defects with their evidence.",
               "The result lists the checked skills, each defect with its evidence, and each "
               "started fix with its result.",
               OfficeReflectionCatalog::kSkillsRole))) {
    ++created;
  }
  return created;
}

}  // namespace naim::office

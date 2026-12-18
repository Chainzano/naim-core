#include "naim/control/office/plane_reflection_service.h"

#include <algorithm>
#include <limits>
#include <regex>
#include <stdexcept>
#include <utility>

#include "naim/control/knowledge/knowledge_vault_service.h"
#include "naim/knowledge/knowledge_types.h"
#include "naim/security/crypto_utils.h"
#include "naim/control/skills/plane_tools_service.h"
#include "naim/control/skills/skill_authoring_service.h"

namespace naim::controller {

namespace {

using nlohmann::json;

const std::regex kBlockId(R"(^[A-Za-z0-9._:-]{1,200}$)");
const std::regex kRelationType(R"(^[a-z][a-z0-9_]{0,31}$)");

}  // namespace

PlaneReflectionService::PlaneReflectionService(const PlaneReflectionKnowledgeTransport& knowledge)
    : knowledge_(knowledge) {}

json PlaneReflectionService::ParseText(const std::string& text, json fallback) {
  auto parsed = json::parse(text, nullptr, false);
  return parsed.is_discarded() ? fallback : parsed;
}

std::string PlaneReflectionService::JobOwner(const std::string& plane_name) {
  return "service_account:plane-office:" + plane_name;
}

HttpResponse PlaneReflectionService::Handle(const std::string& db_path,
                                            const std::string& plane_name,
                                            const HttpRequest& request) const {
  if (request.method != "POST") {
    return KnowledgeVaultService::BuildJsonResponse(405, {{"error", "method_not_allowed"}});
  }
  const auto body = json::parse(request.body, nullptr, false);
  if (!body.is_object() || !body.value("tool", json()).is_string() ||
      !body.value("arguments", json::object()).is_object()) {
    return KnowledgeVaultService::BuildJsonResponse(
        400, {{"error", "invalid_request"}, {"message", "the body is {tool, arguments}"}});
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto state = store.LoadDesiredState(plane_name);
  if (!state) {
    return KnowledgeVaultService::BuildJsonResponse(404, {{"error", "plane_not_found"}});
  }
  try {
    return KnowledgeVaultService::BuildJsonResponse(
        200, Run(db_path, *state, body.at("tool").get<std::string>(),
                 body.value("arguments", json::object())));
  } catch (const std::invalid_argument& error) {
    return KnowledgeVaultService::BuildJsonResponse(
        400, {{"error", "invalid_request"}, {"message", error.what()}});
  }
}

json PlaneReflectionService::Run(const std::string& db_path, const naim::DesiredState& state,
                                 const std::string& tool, const json& arguments) const {
  if (tool.starts_with("naim_knowledge_")) {
    if (!state.knowledge || !state.knowledge->enabled) {
      return Error("knowledge_disabled", "The plane has no Knowledge Vault");
    }
    if (tool == "naim_knowledge_scan") return KnowledgeScan(db_path, state, arguments);
    if (tool == "naim_knowledge_read") return KnowledgeRead(db_path, state, arguments);
    if (tool == "naim_knowledge_search") return KnowledgeSearch(db_path, state, arguments);
    if (tool == "naim_knowledge_link") return KnowledgeLink(db_path, state, arguments);
    if (tool == "naim_knowledge_index") return KnowledgeIndex(db_path, state, arguments);
  }
  if (tool.starts_with("naim_skill_")) {
    naim::ControllerStore store(db_path);
    store.Initialize();
    if (tool == "naim_skill_list") return SkillList(store, state);
    if (tool == "naim_skill_inspect") return SkillInspect(store, state, arguments);
    if (tool == "naim_skill_fix") return SkillFix(store, state, arguments);
    if (tool == "naim_skill_job") return SkillJob(store, state, arguments);
  }
  throw std::invalid_argument("unknown reflection tool: " + tool);
}

// --- Knowledge Vault -------------------------------------------------------

json PlaneReflectionService::KnowledgeScan(const std::string& db_path,
                                           const naim::DesiredState& state,
                                           const json& arguments) const {
  const auto limit = arguments.value("limit", json(kDefaultScanLimit));
  json body{{"plane_id", state.plane_name},
            {"selected_knowledge_ids", SelectedKnowledgeIds(state)},
            {"limit", std::clamp(limit.is_number_integer() ? limit.get<int>() : kDefaultScanLimit,
                                 1, kMaxScanLimit)}};
  const auto after = Text(arguments, "after");
  if (!after.empty()) body["after"] = after;
  const auto answer =
      RuntimeAnswer(knowledge_.Send(db_path, state, "POST", "/v1/structure-scan", body, {}));
  if (!answer || !answer->value("items", json()).is_array()) {
    return Error("knowledge_unavailable", "The Knowledge Vault did not answer the scan");
  }
  int isolated = 0;
  int uncataloged = 0;
  for (const auto& item : answer->at("items")) {
    if (item.value("relations", 0) == 0) ++isolated;
    if (!item.value("cataloged", false)) ++uncataloged;
  }
  return {{"ok", true},
          {"items", answer->at("items")},
          {"without_relations", isolated},
          {"without_catalog", uncataloged},
          {"next", answer->value("next", std::string())},
          {"done", answer->value("done", true)}};
}

json PlaneReflectionService::KnowledgeRead(const std::string& db_path,
                                           const naim::DesiredState& state,
                                           const json& arguments) const {
  const auto block_id = Text(arguments, "block_id");
  const auto block = VisibleBlock(db_path, state, block_id);
  if (!block) return Error("not_found", "The plane has no block '" + block_id + "'");
  auto body = block->value("body", std::string());
  const bool clipped = body.size() > kMaxBodyChars;
  body = TruncateUtf8(std::move(body), kMaxBodyChars);
  const auto payload = block->value("payload", json::object());
  return {{"ok", true},
          {"block_id", block_id},
          {"knowledge_id", block->value("knowledge_id", block_id)},
          {"title", block->value("title", std::string())},
          {"type", block->value("type", std::string("note"))},
          {"tags", payload.is_object() ? payload.value("tags", json::array()) : json::array()},
          {"body", body},
          {"body_clipped", clipped},
          {"relations", Relations(db_path, state, block_id, kMaxReadRelations)}};
}

json PlaneReflectionService::KnowledgeSearch(const std::string& db_path,
                                             const naim::DesiredState& state,
                                             const json& arguments) const {
  const auto query = Text(arguments, "query");
  if (query.empty() || query.size() > kMaxQueryBytes) {
    return Error("invalid_arguments",
                 "query must be a text of 1 to " + std::to_string(kMaxQueryBytes) + " bytes");
  }
  const auto limit = arguments.value("limit", json(kDefaultSearchResults));
  const auto answer = RuntimeAnswer(knowledge_.Send(
      db_path, state, "POST", "/v1/search",
      {{"plane_id", state.plane_name},
       {"query", query},
       {"limit",
        std::clamp(limit.is_number_integer() ? limit.get<int>() : kDefaultSearchResults, 1,
                   kMaxSearchResults)},
       {"selected_knowledge_ids", SelectedKnowledgeIds(state)}},
      {}));
  if (!answer || !answer->value("results", json()).is_array()) {
    return Error("knowledge_unavailable", "The Knowledge Vault did not answer the search");
  }
  json results = json::array();
  for (const auto& item : answer->at("results")) {
    if (!item.is_object() || item.value("mode", std::string()) == "redacted") continue;
    results.push_back({{"block_id", item.value("block_id", std::string())},
                       {"knowledge_id", item.value("knowledge_id", std::string())},
                       {"title", item.value("title", std::string())},
                       {"summary", TruncateUtf8(item.value("summary", std::string()), kSummaryChars)}});
  }
  return {{"ok", true}, {"results", results}};
}

json PlaneReflectionService::KnowledgeLink(const std::string& db_path,
                                           const naim::DesiredState& state,
                                           const json& arguments) const {
  const auto from = Text(arguments, "from_block_id");
  const auto to = Text(arguments, "to_block_id");
  const auto type = arguments.contains("type") ? Text(arguments, "type") : "related";
  if (from == to || !std::regex_match(type, kRelationType)) {
    return Error("invalid_arguments",
                 "a relation joins two different blocks; type matches [a-z][a-z0-9_]{0,31}");
  }
  const auto confidence = arguments.value("confidence", json(0.8));
  if (!confidence.is_number() || confidence.get<double>() <= 0 || confidence.get<double>() > 1) {
    return Error("invalid_arguments", "confidence must be a number above 0 and at most 1");
  }
  for (const auto& id : {from, to}) {
    if (!VisibleBlock(db_path, state, id)) {
      return Error("not_found", "The plane has no block '" + id + "'");
    }
  }
  for (const auto& relation :
       Relations(db_path, state, from, std::numeric_limits<std::size_t>::max())) {
    const bool same_pair = (relation.value("from_block_id", std::string()) == from &&
                            relation.value("to_block_id", std::string()) == to) ||
                           (relation.value("from_block_id", std::string()) == to &&
                            relation.value("to_block_id", std::string()) == from);
    if (same_pair && relation.value("type", std::string()) == type) {
      return {{"ok", true}, {"status", "exists"}, {"relation_id", relation.value("relation_id", "")}};
    }
  }
  const auto answer = RuntimeAnswer(knowledge_.Send(
      db_path, state, "POST", "/v1/relations",
      {{"from_block_id", from},
       {"to_block_id", to},
       {"type", type},
       {"confidence", confidence},
       {"created_by", "office-reflection:" + state.plane_name}},
      {}));
  if (!answer || !answer->value("relation", json()).is_object()) {
    return Error("knowledge_unavailable", "The Knowledge Vault did not write the relation");
  }
  return {{"ok", true},
          {"status", "created"},
          {"relation_id", answer->at("relation").value("relation_id", std::string())}};
}

json PlaneReflectionService::KnowledgeIndex(const std::string& db_path,
                                            const naim::DesiredState& state,
                                            const json& arguments) const {
  const auto block_id = Text(arguments, "block_id");
  const auto hints = arguments.value("hints", json());
  if (!hints.is_array() || hints.empty() || hints.size() > kMaxHints ||
      std::any_of(hints.begin(), hints.end(), [](const json& hint) {
        return !hint.is_string() || hint.get_ref<const std::string&>().empty() ||
               hint.get_ref<const std::string&>().size() > kMaxHintChars;
      })) {
    return Error("invalid_arguments", "hints must be 1 to " + std::to_string(kMaxHints) +
                                          " texts of 1 to " + std::to_string(kMaxHintChars) +
                                          " bytes");
  }
  const auto block = VisibleBlock(db_path, state, block_id);
  if (!block) return Error("not_found", "The plane has no block '" + block_id + "'");
  const auto knowledge_id = block->value("knowledge_id", block_id);
  // One catalog object of the reflection of this plane for each knowledge
  // id; a later index of the same knowledge replaces its hints. Planes that
  // select the same knowledge have their own objects.
  const auto object_id = "reflection:" + state.plane_name + ":" + knowledge_id;
  const auto answer = RuntimeAnswer(knowledge_.Send(
      db_path, state, "POST", "/v1/catalog",
      {{"object_id", object_id},
       {"knowledge_id", knowledge_id},
       {"hints", hints},
       {"scope_ids", block->value("scope_ids", json::array())},
       {"origin", "office-reflection"},
       {"plane_id", state.plane_name}},
      {}));
  if (!answer || answer->value("status", std::string()) != "stored") {
    return Error("knowledge_unavailable", "The Knowledge Vault did not write the catalog entry");
  }
  return {{"ok", true}, {"status", "stored"}, {"object_id", object_id}};
}

std::optional<json> PlaneReflectionService::VisibleBlock(const std::string& db_path,
                                                         const naim::DesiredState& state,
                                                         const std::string& block_id) const {
  if (!ValidBlockId(block_id)) return std::nullopt;
  const auto answer = RuntimeAnswer(
      knowledge_.Send(db_path, state, "GET", "/v1/blocks/" + block_id, nullptr, {}));
  if (!answer || answer->value("status", std::string()) == "deleted") return std::nullopt;
  const auto block = answer->value("block", json());
  if (!block.is_object()) return std::nullopt;
  const auto selected = SelectedKnowledgeIds(state);
  const bool in_plane =
      block.value("owner_plane_id", std::string()) == state.plane_name ||
      std::find(selected.begin(), selected.end(), block.value("knowledge_id", json())) !=
          selected.end();
  const auto payload = block.value("payload", json::object());
  const bool hidden = payload.is_object() && payload.value("visibility", json()) == "private";
  if (!in_plane || hidden ||
      !naim::knowledge::KnowledgeScopeAllowed(block.value("scope_ids", json::array()), {})) {
    return std::nullopt;
  }
  return std::optional<json>(block);
}

bool PlaneReflectionService::ValidBlockId(const std::string& block_id) {
  // "." and ".." would change the runtime path.
  return std::regex_match(block_id, kBlockId) &&
         block_id.find_first_not_of('.') != std::string::npos;
}

json PlaneReflectionService::Relations(const std::string& db_path,
                                       const naim::DesiredState& state,
                                       const std::string& block_id, std::size_t limit) const {
  // The runtime gives only the relations whose both blocks the plane sees.
  const auto answer = RuntimeAnswer(knowledge_.Send(
      db_path, state, "GET", "/v1/blocks/" + block_id + "/neighbors", nullptr,
      {{"plane_id", state.plane_name},
       {"selected_knowledge_ids", SelectedKnowledgeIds(state).dump()}}));
  json relations = json::array();
  if (!answer) return relations;
  for (const auto& edge : answer->value("neighbors", json::array())) {
    if (!edge.is_object() || relations.size() >= limit) continue;
    relations.push_back({{"relation_id", edge.value("relation_id", std::string())},
                         {"type", edge.value("type", std::string("related"))},
                         {"from_block_id", edge.value("from_block_id", std::string())},
                         {"to_block_id", edge.value("to_block_id", std::string())}});
  }
  return relations;
}

std::optional<json> PlaneReflectionService::RuntimeAnswer(const HttpResponse& response) {
  if (response.status_code < 200 || response.status_code >= 300) return std::nullopt;
  auto parsed = json::parse(response.body, nullptr, false);
  if (!parsed.is_object()) return std::nullopt;
  return parsed;
}

json PlaneReflectionService::SelectedKnowledgeIds(const naim::DesiredState& state) {
  json selected = json::array();
  if (state.knowledge) {
    for (const auto& id : state.knowledge->selected_knowledge_ids) {
      if (!id.empty()) selected.push_back(id);
    }
  }
  return selected;
}

// --- SkillsFactory ---------------------------------------------------------

std::optional<naim::PlaneSkillCatalogRecord> PlaneReflectionService::AttachedSkill(
    naim::ControllerStore& store, const naim::DesiredState& state, const std::string& skill_id) {
  if (!state.skills || !state.skills->enabled) return std::nullopt;
  const auto& ids = state.skills->factory_skill_ids;
  if (std::find(ids.begin(), ids.end(), skill_id) == ids.end()) return std::nullopt;
  for (auto& record : store.LoadPlaneSkillCatalog(state.plane_name, {skill_id})) {
    if (record.skill.id == skill_id) return record;
  }
  return std::nullopt;
}

std::string PlaneReflectionService::ChangeProblem(naim::ControllerStore& store,
                                                  const std::string& plane_name,
                                                  const std::string& skill_id,
                                                  const std::string& kind) {
  if (!CurrentAuthoringPolicy(store, plane_name)) {
    return "This plane does not let the model change skills";
  }
  if (kind != "program") return "Only the operator changes an instructions skill";
  return ModelSkillChangeProblem(store, skill_id, plane_name);
}

json PlaneReflectionService::SkillList(naim::ControllerStore& store,
                                       const naim::DesiredState& state) const {
  json skills = json::array();
  if (state.skills && state.skills->enabled) {
    for (const auto& record :
         store.LoadPlaneSkillCatalog(state.plane_name, state.skills->factory_skill_ids)) {
      const auto kind = record.current ? record.current->kind : std::string();
      const auto problem = ChangeProblem(store, state.plane_name, record.skill.id, kind);
      json item{{"skill_id", record.skill.id},
                {"name", record.skill.name},
                {"kind", kind},
                {"version", record.skill.current_version},
                {"summary", record.current ? FirstLine(record.current->usage) : std::string()},
                {"enabled", !record.binding || record.binding->enabled},
                {"blocked_reason", record.skill.blocked_reason},
                {"model_blocks",
                 store.LoadSkillModelBlocks(state.plane_name, record.skill.id).size()},
                {"runs", CallSummary(store.LoadRecentSkillCalls(state.plane_name, record.skill.id,
                                                                kRecentCalls))},
                {"changeable", problem.empty()}};
      if (!problem.empty()) item["change_problem"] = problem;
      skills.push_back(std::move(item));
    }
  }
  return {{"ok", true}, {"skills", skills}};
}

json PlaneReflectionService::SkillInspect(naim::ControllerStore& store,
                                          const naim::DesiredState& state,
                                          const json& arguments) const {
  const auto skill_id = Text(arguments, "skill_id");
  const auto record = AttachedSkill(store, state, skill_id);
  if (!record || !record->current) {
    return Error("not_found", "The plane has no skill '" + skill_id + "' with a current version");
  }
  const auto& version = *record->current;
  json card{{"skill_id", skill_id},
            {"name", record->skill.name},
            {"kind", version.kind},
            {"version", version.version},
            {"usage", version.usage},
            {"inputSchema", ParseText(version.input_schema_json, json::object())},
            {"effects", version.effects},
            {"ctxGroups", version.ctx_groups ? json(*version.ctx_groups) : json(nullptr)},
            {"blocked_reason", record->skill.blocked_reason}};
  if (version.kind == "program") AddProgramFiles(store, version, &card);
  const auto calls = store.LoadRecentSkillCalls(state.plane_name, skill_id, kRecentCalls);
  json runs = json::array();
  for (std::size_t i = 0; i < calls.size() && i < kInspectRuns; ++i) {
    runs.push_back(CallJson(calls[i]));
  }
  json blocks = json::array();
  for (const auto& block : store.LoadSkillModelBlocks(state.plane_name, skill_id)) {
    blocks.push_back({{"version", block.version}, {"reason", block.reason}});
  }
  const auto problem = ChangeProblem(store, state.plane_name, skill_id, version.kind);
  json result{{"ok", true},
              {"skill", card},
              {"runs", CallSummary(calls)},
              {"recent_runs", runs},
              {"model_blocks", blocks},
              {"reflection_jobs", RecentJobs(store, state.plane_name, skill_id)},
              {"changeable", problem.empty()}};
  if (!problem.empty()) result["change_problem"] = problem;
  return result;
}

void PlaneReflectionService::AddProgramFiles(naim::ControllerStore& store,
                                             const naim::SkillVersionRecord& version,
                                             json* card) {
  AddSkillPackage(store, version, card);
  std::size_t budget = kMaxPackageChars;
  for (auto& file : (*card)["files"]) {
    if (!file.contains("content")) {
      file.erase("contentBase64");
      file["content"] = "(binary file)";
      continue;
    }
    auto content = file.at("content").get<std::string>();
    const auto limit = std::min(kMaxFileChars, budget);
    file["clipped"] = content.size() > limit;
    content = TruncateUtf8(std::move(content), limit);
    budget -= content.size();
    file["content"] = std::move(content);
  }
}

json PlaneReflectionService::RecentJobs(naim::ControllerStore& store,
                                        const std::string& plane_name,
                                        const std::string& skill_id) {
  json jobs = json::array();
  for (const auto& job :
       store.LoadSkillAuthoringJobs(plane_name, JobOwner(plane_name), std::nullopt, kLoadedJobs)) {
    if (job.skill_id == skill_id && jobs.size() < kInspectJobs) {
      jobs.push_back({{"job_id", job.id}, {"status", job.status}, {"created_at", job.created_at}});
    }
  }
  return jobs;
}

json PlaneReflectionService::SkillFix(naim::ControllerStore& store,
                                      const naim::DesiredState& state,
                                      const json& arguments) const {
  const auto skill_id = Text(arguments, "skill_id");
  const auto findings = Text(arguments, "findings");
  const auto change = Text(arguments, "change");
  if (findings.empty() || findings.size() > kMaxFindingsBytes || change.empty() ||
      change.size() > kMaxChangeBytes) {
    return Error("invalid_arguments", "findings (at most " + std::to_string(kMaxFindingsBytes) +
                                          " bytes) and change (at most " +
                                          std::to_string(kMaxChangeBytes) +
                                          " bytes) are required");
  }
  const auto record = AttachedSkill(store, state, skill_id);
  if (!record || !record->current) {
    return Error("not_found", "The plane has no skill '" + skill_id + "' with a current version");
  }
  if (const auto problem =
          ChangeProblem(store, state.plane_name, skill_id, record->current->kind);
      !problem.empty()) {
    return Error("not_allowed", problem + ". Report the findings in the task result.");
  }
  naim::SkillAuthoringJobRecord job;
  job.id = naim::ComputeSha256Hex(naim::RandomTokenBase64(32)).substr(0, 32);
  job.plane_name = state.plane_name;
  job.owner_kind = JobOwner(state.plane_name);
  job.skill_id = skill_id;
  job.task = "The office reflection of the plane checked the skill \"" + skill_id +
             "\" (version " + std::to_string(record->current->version) +
             ") and found defects.\nFindings: " + findings + "\nRequired change: " + change +
             "\nRead the skill with skill_read and includePackage first. Keep the purpose of the "
             "skill and its arguments and result unless the findings show that they are wrong. "
             "Fix the code and the usage text, add a test that fails on the defect, and send the "
             "new version with skill_draft.";
  if (const auto refused = store.InsertSkillAuthoringJob(job, kMaxOpenSkillAuthoringJobsPerOwner,
                                                         kMaxOpenSkillAuthoringJobsPerPlane);
      !refused.empty()) {
    return Error("job_limit",
                 refused == "owner_limit"
                     ? "The office has " + std::to_string(kMaxOpenSkillAuthoringJobsPerOwner) +
                           " open skill fixes in this plane"
                     : "The plane has " + std::to_string(kMaxOpenSkillAuthoringJobsPerPlane) +
                           " open skill creation jobs");
  }
  NotifySkillAuthoringWorkers();
  return {{"ok", true}, {"job_id", job.id}, {"status", "queued"}, {"skill_id", skill_id}};
}

json PlaneReflectionService::SkillJob(naim::ControllerStore& store,
                                      const naim::DesiredState& state,
                                      const json& arguments) const {
  const auto job = store.LoadSkillAuthoringJob(Text(arguments, "job_id"));
  if (!job || job->plane_name != state.plane_name ||
      job->owner_kind != JobOwner(state.plane_name)) {
    return Error("not_found", "The office has no such skill fix");
  }
  const bool open = job->status == "queued" || job->status == "running";
  return {{"ok", true}, {"done", !open}, {"job", SkillAuthoringJobJson(*job)}};
}

json PlaneReflectionService::CallSummary(const std::vector<naim::SkillCallRecord>& calls) {
  int failed = 0;
  std::string last_error;
  for (const auto& call : calls) {
    if (call.status != "failed") continue;
    ++failed;
    if (last_error.empty()) last_error = CallJson(call).value("error", std::string());
  }
  return {{"total", calls.size()}, {"failed", failed}, {"last_error", last_error}};
}

json PlaneReflectionService::CallJson(const naim::SkillCallRecord& call) {
  json item{{"version", call.version},
            {"status", call.status},
            {"placement", call.placement},
            {"duration_ms", call.duration_ms},
            {"created_at", call.created_at}};
  const auto result = ParseText(call.result_json, json(nullptr));
  if (call.status == "failed" && result.is_object()) {
    std::string error = result.value("error", json()).is_string()
                            ? result.at("error").get<std::string>()
                            : std::string("failed");
    if (result.value("message", json()).is_string()) {
      error += ": " + result.at("message").get<std::string>();
    }
    item["error"] = TruncateUtf8(std::move(error), kErrorChars);
  }
  return item;
}

json PlaneReflectionService::Error(const std::string& code, const std::string& message) {
  return {{"ok", false}, {"error", code}, {"message", message}};
}

std::string PlaneReflectionService::Text(const json& arguments, const char* key) {
  return arguments.is_object() && arguments.value(key, json()).is_string()
             ? arguments.at(key).get<std::string>()
             : std::string();
}

std::string PlaneReflectionService::FirstLine(const std::string& text) {
  std::size_t start = 0;
  // Skip the heading lines of a program usage.
  for (;;) {
    const auto end = text.find('\n', start);
    const auto line = text.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!line.empty() && line.front() != '#') return TruncateUtf8(line, kSummaryLineChars);
    if (end == std::string::npos) return {};
    start = end + 1;
  }
}

}  // namespace naim::controller

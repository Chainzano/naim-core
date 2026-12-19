#include "naim/control/plane/plane_state_lock.h"
#include "naim/control/skills/skills_factory_service.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <iostream>
#include <set>
#include <stdexcept>
#include <utility>

#include "naim/control/infra/controller_time_support.h"
#include "naim/control/skills/built_in_skill_seed.h"
#include "naim/control/skills/plane_skill_egress_grant_service.h"
#include "naim/control/skills/skill_version_input.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::controller {

namespace {

using nlohmann::json;

constexpr std::size_t kMaxSkillNameBytes = 160;
constexpr std::size_t kMaxGroupPathBytes = 512;
constexpr std::size_t kMaxReasonBytes = 2000;
constexpr std::size_t kMaxTestReportBytes = 16000;
// The static checks of the skill runner. The tests are one more check.
const std::vector<std::string> kProgramChecks{"syntax",      "imports",   "calls",
                                              "attributes",  "determinism", "hierarchy",
                                              "ctx_groups",  "package",   "schemas"};

std::vector<std::string> LoadPlaneNamesUsingSkill(const std::vector<naim::DesiredState>& states,
                                                  const std::string& skill_id) {
  std::vector<std::string> result;
  for (const auto& state : states) {
    if (!state.skills.has_value()) {
      continue;
    }
    const auto& ids = state.skills->factory_skill_ids;
    if (std::find(ids.begin(), ids.end(), skill_id) != ids.end()) {
      result.push_back(state.plane_name);
    }
  }
  std::sort(result.begin(), result.end());
  return result;
}

bool PathMatchesOrIsDescendant(const std::string& path, const std::string& prefix) {
  return path == prefix || path.starts_with(prefix + "/");
}

std::string NormalizeGroupPath(const std::string& raw_value) {
  std::vector<std::string> segments;
  std::string current;
  for (const char ch : raw_value) {
    if (ch == '/' || ch == '\\') {
      if (!current.empty()) {
        segments.push_back(current);
        current.clear();
      }
      continue;
    }
    current.push_back(ch);
  }
  if (!current.empty()) {
    segments.push_back(current);
  }

  std::string normalized;
  for (const auto& segment : segments) {
    const auto start = segment.find_first_not_of(" \t\r\n");
    const auto end = segment.find_last_not_of(" \t\r\n");
    if (start == std::string::npos || end == std::string::npos) {
      continue;
    }
    if (!normalized.empty()) {
      normalized += "/";
    }
    normalized += segment.substr(start, end - start + 1);
  }
  return normalized;
}

std::string RewriteGroupPathPrefix(const std::string& path, const std::string& from_prefix,
                                   const std::string& to_prefix) {
  if (path == from_prefix) {
    return to_prefix;
  }
  if (!path.starts_with(from_prefix + "/")) {
    return path;
  }
  const std::string suffix = path.substr(from_prefix.size() + 1);
  return to_prefix.empty() ? suffix : to_prefix + "/" + suffix;
}

std::vector<std::string> RemoveSkillId(const std::vector<std::string>& items,
                                       const std::string& skill_id) {
  std::vector<std::string> result;
  for (const auto& item : items) {
    if (item != skill_id) {
      result.push_back(item);
    }
  }
  return result;
}

std::string Now() { return ControllerTimeSupport::UtcNowSqlTimestamp(); }

using NotFound = SkillsFactoryService::NotFound;
using Conflict = SkillsFactoryService::Conflict;

// Limits of stored versions: drafts wait for a review, and every version
// keeps its package blob.
constexpr int kMaxDraftVersions = 10;
constexpr int kMaxVersions = 500;

naim::SkillsFactorySkillRecord RequireSkill(naim::ControllerStore& store,
                                            const std::string& skill_id) {
  auto skill = store.LoadSkillsFactorySkill(skill_id);
  if (!skill) throw NotFound("skill '" + skill_id + "' not found");
  return *skill;
}

naim::SkillVersionRecord RequireVersion(naim::ControllerStore& store, const std::string& skill_id,
                                        int version) {
  auto record = store.LoadSkillVersion(skill_id, version);
  if (!record) {
    throw NotFound("version " + std::to_string(version) + " of skill '" + skill_id +
                   "' not found");
  }
  return *record;
}

int NextVersion(naim::ControllerStore& store, const std::string& skill_id) {
  const auto versions = store.LoadSkillVersions(skill_id);
  return versions.empty() ? 1 : versions.back().version + 1;
}

// The approved versions from the root skill to the parent of `version`.
std::vector<naim::SkillVersionRecord> ParentChain(naim::ControllerStore& store,
                                                  const naim::SkillVersionRecord& version) {
  std::vector<naim::SkillVersionRecord> chain;
  std::set<std::string> seen{version.skill_id};
  auto parent = version.extends;
  while (parent) {
    if (!seen.insert(parent->skill_id).second) {
      throw std::invalid_argument("the skill chain has a cycle at '" + parent->skill_id + "'");
    }
    auto record = store.LoadSkillVersion(parent->skill_id, parent->version);
    if (!record) {
      throw std::invalid_argument("parent version " + std::to_string(parent->version) +
                                  " of skill '" + parent->skill_id + "' not found");
    }
    if (record->kind != "program") {
      throw std::invalid_argument("a program skill can extend only a program skill");
    }
    chain.insert(chain.begin(), *record);
    if (static_cast<int>(chain.size()) + 1 > kMaxChainDepth) {
      throw std::invalid_argument("the skill chain is deeper than 4 levels");
    }
    parent = record->extends;
  }
  return chain;
}

}  // namespace

// Every version of the parent chain must be approved, and no skill of the
// chain may be blocked. Returns the first problem, or an empty text.
std::string SkillChainProblem(naim::ControllerStore& store,
                              const naim::SkillVersionRecord& version) {
  for (const auto& ancestor : ParentChain(store, version)) {
    if (ancestor.review_status != "approved") {
      return "version " + std::to_string(ancestor.version) + " of skill '" + ancestor.skill_id +
             "' in the chain is " + ancestor.review_status;
    }
    const auto skill = store.LoadSkillsFactorySkill(ancestor.skill_id);
    if (!skill) return "skill '" + ancestor.skill_id + "' in the chain was deleted";
    if (!skill->blocked_reason.empty()) {
      return "skill '" + ancestor.skill_id + "' in the chain is blocked: " +
             skill->blocked_reason;
    }
  }
  return "";
}

std::vector<naim::SkillVersionRecord> SkillRunnerVersions(naim::ControllerStore& store,
                                                          const naim::SkillVersionRecord& version) {
  auto chain = ParentChain(store, version);
  chain.push_back(version);
  return chain;
}

json SkillRunnerPackage(const naim::SkillVersionRecord& version) {
  return json{{"skillId", version.skill_id},
              {"version", version.version},
              {"entrypoint", version.entrypoint},
              {"effects", version.effects},
              {"ctxGroups", version.ctx_groups.value_or(std::vector<std::string>{})},
              {"egress", json::parse(version.egress_json, nullptr, false).is_array()
                             ? json::parse(version.egress_json)
                             : json::array()}};
}

json BuildSkillRunnerChain(naim::ControllerStore& store, const naim::SkillVersionRecord& version) {
  json packages = json::array();
  for (const auto& item : SkillRunnerVersions(store, version)) {
    const auto blob = store.LoadSkillPackage(item.package_sha256);
    if (!blob) throw std::runtime_error("the package " + item.package_sha256 + " is missing");
    auto package = SkillRunnerPackage(item);
    package["files"] = json::parse(blob->content).at("files");
    packages.push_back(std::move(package));
  }
  return packages;
}

namespace {

void RequireChainRules(naim::ControllerStore& store, const naim::SkillVersionRecord& version) {
  const auto chain = ParentChain(store, version);
  if (chain.empty()) return;
  if (const auto problem = SkillChainProblem(store, version); !problem.empty()) {
    throw std::invalid_argument(problem);
  }
  const auto& parent = chain.back();
  // The parent code runs in the call of the child, and the executor checks
  // the effects and the ctx groups of the called version. So the child
  // declares them all.
  for (const auto& effect : parent.effects) {
    if (effect != "none" &&
        std::find(version.effects.begin(), version.effects.end(), effect) ==
            version.effects.end()) {
      throw std::invalid_argument("the child skill must declare the parent effect " + effect);
    }
  }
  if (!parent.ctx_groups || !version.ctx_groups) {
    throw std::invalid_argument("the parent and the child skill need ctxGroups");
  }
  for (const auto& group : *parent.ctx_groups) {
    if (std::find(version.ctx_groups->begin(), version.ctx_groups->end(), group) ==
        version.ctx_groups->end()) {
      throw std::invalid_argument("the child skill must declare the parent ctx group " + group);
    }
  }
}

json ParseJsonText(const std::string& text, json fallback) {
  auto value = json::parse(text.empty() ? fallback.dump() : text, nullptr, false);
  return value.is_discarded() ? fallback : value;
}

std::string Bounded(std::string text, std::size_t limit) {
  if (text.size() <= limit) return text;
  auto size = limit;
  while (size > 0 && (static_cast<unsigned char>(text[size]) & 0xC0) == 0x80) --size;
  text.resize(size);
  return text;
}

// Runs an action when the scope ends, also after an exception.
class ScopeExit final {
 public:
  explicit ScopeExit(std::function<void()> action) : action_(std::move(action)) {}
  ScopeExit(const ScopeExit&) = delete;
  ScopeExit& operator=(const ScopeExit&) = delete;
  ~ScopeExit() {
    try {
      action_();
    } catch (const std::exception& error) {
      std::cerr << "[naim-controller] skills factory: " << error.what() << "\n";
    }
  }

 private:
  std::function<void()> action_;
};

}  // namespace

SkillsFactoryService::SkillsFactoryService(PlaneMutationService plane_mutation_service,
                                           ResolveArtifactsRootFn resolve_artifacts_root,
                                           const ControllerNodeNames& nodes,
                                           SkillRunnerCall skill_runner,
                                           PlaneSkillRunnerFn plane_skill_runner)
    : plane_mutation_service_(std::move(plane_mutation_service)),
      nodes_(nodes),
      resolve_artifacts_root_(std::move(resolve_artifacts_root)),
      skill_runner_(std::move(skill_runner)),
      plane_skill_runner_(std::move(plane_skill_runner)) {}

std::string SkillsFactoryService::GenerateSkillId() {
  static std::atomic<unsigned long long> counter{0};
  const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  return "skill-" + std::to_string(now) + "-" + std::to_string(++counter);
}

SkillsFactoryService::GroupMutationInput SkillsFactoryService::ParseGroupMutationInput(
    const json& payload, const char* key) {
  if (!payload.is_object()) {
    throw std::invalid_argument("request body must be a JSON object");
  }
  if (!payload.contains(key) || !payload.at(key).is_string()) {
    throw std::invalid_argument(std::string(key) + " must be a string");
  }
  const std::string normalized = NormalizeGroupPath(payload.at(key).get<std::string>());
  if (normalized.empty()) {
    throw std::invalid_argument(std::string(key) + " must not be empty");
  }
  return GroupMutationInput{normalized};
}

json SkillsFactoryService::BuildSkillSummary(
    naim::ControllerStore& store, const naim::SkillsFactorySkillRecord& skill,
    const std::vector<naim::DesiredState>& desired_states) const {
  std::optional<naim::SkillVersionRecord> current;
  if (skill.current_version > 0) {
    current = store.LoadSkillVersion(skill.id, skill.current_version);
  }
  const auto plane_names = LoadPlaneNamesUsingSkill(desired_states, skill.id);
  return json{
      {"id", skill.id},
      {"name", skill.name},
      {"group_path", skill.group_path},
      {"internal", skill.internal},
      {"current_version", skill.current_version},
      {"blocked_reason", skill.blocked_reason},
      {"kind", current ? current->kind : ""},
      {"usage_summary", current ? UsageSummary(current->usage) : ""},
      {"review_status", current ? current->review_status : ""},
      {"created_at", skill.created_at},
      {"updated_at", skill.updated_at},
      {"plane_names", plane_names},
      {"plane_count", static_cast<int>(plane_names.size())},
  };
}

json SkillsFactoryService::BuildListPayload(const std::string& db_path) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  EnsureAllBuiltInSkills(store);
  const auto desired_states = store.LoadDesiredStates();
  json items = json::array();
  for (const auto& skill : store.LoadSkillsFactorySkills()) {
    items.push_back(BuildSkillSummary(store, skill, desired_states));
  }
  json groups = json::array();
  for (const auto& group : store.LoadSkillsFactoryGroups()) {
    groups.push_back(json{{"path", group.path}});
  }
  return json{{"storage_backend", "rocksdb"}, {"skills", items}, {"groups", groups}};
}

json SkillsFactoryService::BuildSkillPayload(const std::string& db_path,
                                             const std::string& skill_id) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  EnsureAllBuiltInSkills(store);
  const auto skill = RequireSkill(store, skill_id);
  auto payload = BuildSkillSummary(store, skill, store.LoadDesiredStates());
  json versions = json::array();
  for (const auto& version : store.LoadSkillVersions(skill_id)) {
    versions.push_back(json{{"version", version.version},
                            {"kind", version.kind},
                            {"status", version.review_status},
                            {"reason", version.review_reason},
                            {"extends", version.extends
                                            ? json{{"skillId", version.extends->skill_id},
                                                   {"version", version.extends->version}}
                                            : json(nullptr)},
                            {"author", ParseJsonText(version.author_json, json::object())},
                            {"createdAt", version.created_at},
                            {"reviewedAt", version.reviewed_at}});
  }
  payload["versions"] = std::move(versions);
  return payload;
}

json SkillsFactoryService::CreateSkill(const std::string& db_path, const json& payload) const {
  if (!payload.is_object()) {
    throw std::invalid_argument("request body must be a JSON object");
  }
  for (const auto& [name, value] : payload.items()) {
    if (name != "id" && name != "name" && name != "group_path" && name != "internal") {
      throw std::invalid_argument("a new skill has no field " + name +
                                  "; create a version for its content");
    }
  }
  naim::SkillsFactorySkillRecord skill;
  if (payload.contains("id") && !payload.at("id").is_string()) {
    throw std::invalid_argument("id must be a string");
  }
  skill.id = payload.contains("id") ? payload.at("id").get<std::string>() : GenerateSkillId();
  if (!IsProgramSkillId(skill.id)) {
    throw std::invalid_argument(
        "id uses a-z, 0-9 and '-', starts with a letter and has at most 64 characters");
  }
  if (!payload.contains("name") || !payload.at("name").is_string() ||
      payload.at("name").get_ref<const std::string&>().empty() ||
      payload.at("name").get_ref<const std::string&>().size() > kMaxSkillNameBytes) {
    throw std::invalid_argument("name must be a non-empty string of at most 160 bytes");
  }
  skill.name = payload.at("name").get<std::string>();
  if (payload.contains("group_path")) {
    if (!payload.at("group_path").is_string() ||
        payload.at("group_path").get_ref<const std::string&>().size() > kMaxGroupPathBytes) {
      throw std::invalid_argument("group_path must be a string of at most 512 bytes");
    }
    skill.group_path = NormalizeGroupPath(payload.at("group_path").get<std::string>());
  }
  if (payload.contains("internal")) {
    if (!payload.at("internal").is_boolean()) {
      throw std::invalid_argument("internal must be a boolean");
    }
    skill.internal = payload.at("internal").get<bool>();
  }
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  if (store.LoadSkillsFactorySkill(skill.id)) {
    throw Conflict("skill '" + skill.id + "' already exists");
  }
  skill.created_at = skill.updated_at = Now();
  store.SaveSkillsFactorySkill(skill);
  if (!skill.group_path.empty()) {
    store.UpsertSkillsFactoryGroup({skill.group_path, "", ""});
  }
  return BuildSkillPayload(db_path, skill.id);
}

json SkillsFactoryService::UpdateSkill(const std::string& db_path, const std::string& skill_id,
                                       const json& payload) const {
  if (!payload.is_object()) {
    throw std::invalid_argument("request body must be a JSON object");
  }
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto skill = RequireSkill(store, skill_id);
  for (const auto& [name, value] : payload.items()) {
    if (name == "name") {
      if (!value.is_string() || value.get_ref<const std::string&>().empty() ||
          value.get_ref<const std::string&>().size() > kMaxSkillNameBytes) {
        throw std::invalid_argument("name must be a non-empty string of at most 160 bytes");
      }
      skill.name = value.get<std::string>();
    } else if (name == "group_path") {
      if (!value.is_string() || value.get_ref<const std::string&>().size() > kMaxGroupPathBytes) {
        throw std::invalid_argument("group_path must be a string of at most 512 bytes");
      }
      skill.group_path = NormalizeGroupPath(value.get<std::string>());
    } else if (name == "internal") {
      if (!value.is_boolean()) throw std::invalid_argument("internal must be a boolean");
      skill.internal = value.get<bool>();
    } else {
      throw std::invalid_argument("a skill update has no field " + name +
                                  "; create a version for its content");
    }
  }
  skill.updated_at = Now();
  store.SaveSkillsFactorySkill(skill);
  if (!skill.group_path.empty()) {
    store.UpsertSkillsFactoryGroup({skill.group_path, "", ""});
  }
  return BuildSkillPayload(db_path, skill_id);
}

json SkillsFactoryService::DeleteSkill(const std::string& db_path, const std::string& skill_id,
                                       const std::string& fallback_artifacts_root) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto require_not_extended = [&] {
    RequireSkill(store, skill_id);
    for (const auto& version : store.LoadAllSkillVersions()) {
      if (version.skill_id != skill_id && version.extends &&
          version.extends->skill_id == skill_id) {
        throw Conflict("skill '" + version.skill_id + "' extends skill '" + skill_id +
                       "'; delete or change it first");
      }
    }
  };
  require_not_extended();
  // A save of a plane takes the lock of the plane and then SkillsFactoryWriteMutex.
  // Do not hold the mutex here: the opposite order can stop both threads.
  for (const auto& listed : store.LoadDesiredStates()) {
    const PlaneStateLock lock(db_path, listed.plane_name);
    auto next_state = store.LoadDesiredState(listed.plane_name);
    if (!next_state.has_value() || !next_state->skills.has_value()) continue;
    auto& ids = next_state->skills->factory_skill_ids;
    if (std::find(ids.begin(), ids.end(), skill_id) == ids.end()) continue;
    ids = RemoveSkillId(ids, skill_id);
    const std::string artifacts_root =
        resolve_artifacts_root_(db_path, listed.plane_name, fallback_artifacts_root);
    const auto result = plane_mutation_service_.ExecuteUpsertPlaneStateAction(
        db_path, naim::SerializeDesiredStateJson(*next_state), artifacts_root,
        listed.plane_name, "skills-factory:detach");
    if (result.exit_code != 0) {
      throw std::runtime_error(result.output.empty() ? "failed to persist plane desired state"
                                                     : result.output);
    }
  }
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  require_not_extended();
  for (const auto& state : store.LoadDesiredStates()) {
    if (state.skills.has_value() &&
        std::ranges::contains(state.skills->factory_skill_ids, skill_id)) {
      throw Conflict("plane '" + state.plane_name + "' attached skill '" + skill_id +
                     "' during the delete; delete it again");
    }
  }
  // The broker keeps a grant until its expiry: revoke the grants there
  // before the delete removes their records.
  for (const auto& desired_state : store.LoadDesiredStates()) {
    PlaneSkillEgressGrantService(nodes_).RevokeSkill(db_path, desired_state.plane_name, skill_id);
  }
  store.DeleteSkillsFactorySkill(skill_id);
  return json{{"status", "deleted"}, {"skill_id", skill_id}};
}

json SkillsFactoryService::CreateVersion(const std::string& db_path, const std::string& skill_id,
                                         const json& payload) const {
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto skill = RequireSkill(store, skill_id);
  const auto versions = store.LoadSkillVersions(skill_id);
  const auto drafts = std::count_if(versions.begin(), versions.end(), [](const auto& version) {
    return version.review_status == "draft";
  });
  if (drafts >= kMaxDraftVersions || static_cast<int>(versions.size()) >= kMaxVersions) {
    throw Conflict("skill '" + skill_id + "' has too many draft or stored versions");
  }
  const int number = versions.empty() ? 1 : versions.back().version + 1;
  auto parsed = ParseSkillVersionInput(payload, skill_id, number, Now());
  // The first version sets the kind of the skill. Child skills need a parent
  // that stays a program, and planes select text skills by their kind.
  if (!versions.empty() && versions.front().kind != parsed.record.kind) {
    throw std::invalid_argument("skill '" + skill_id + "' is a " + versions.front().kind +
                                " skill; its versions keep that kind");
  }
  if (parsed.record.kind == "program") {
    RequireChainRules(store, parsed.record);
  }
  skill.updated_at = Now();
  std::vector<naim::SkillPackageBlob> packages;
  if (parsed.package) packages.push_back(*parsed.package);
  store.SaveSkillsFactorySkill(skill, {parsed.record}, packages);
  return SkillVersionJson(parsed.record);
}

json SkillsFactoryService::BuildVersionPayload(const std::string& db_path,
                                               const std::string& skill_id, int version) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  return SkillVersionJson(RequireVersion(store, skill_id, version));
}

json SkillsFactoryService::BuildPackagePayload(const std::string& db_path,
                                               const std::string& skill_id, int version) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto record = RequireVersion(store, skill_id, version);
  if (record.package_sha256.empty()) {
    throw NotFound("version " + std::to_string(version) + " of skill '" + skill_id +
                   "' has no package");
  }
  const auto blob = store.LoadSkillPackage(record.package_sha256);
  if (!blob) throw std::runtime_error("the package " + record.package_sha256 + " is missing");
  auto payload = json::parse(blob->content);
  payload["sha256"] = record.package_sha256;
  return payload;
}

// The caller holds SkillsFactoryWriteMutex, so no other write of this
// process changes the records while the skill runner works.
naim::SkillVersionRecord SkillsFactoryService::Review(naim::ControllerStore& store,
                                                      naim::SkillVersionRecord version,
                                                      const SkillRunnerCall& runner,
                                                      bool revoked) const {
  auto skill = RequireSkill(store, version.skill_id);
  const int previous = skill.current_version;
  bool passed = true;
  if (version.kind == "instructions") {
    version.review_checks = {"schema"};
  } else {
    RequireChainRules(store, version);
    const auto chain = BuildSkillRunnerChain(store, version);
    const auto check = runner(
        "check", json{{"chain", chain},
                      {"inputSchema", ParseJsonText(version.input_schema_json, json::object())},
                      {"outputSchema", ParseJsonText(version.output_schema_json, json::object())}});
    version.review_problems_json = check.value("problems", json::array()).dump();
    if (!check.value("passed", false)) {
      passed = false;
      version.review_checks.clear();
      version.review_reason = "static checks failed";
    } else {
      version.review_checks = kProgramChecks;
      auto report = runner(
          "test", json{{"chain", chain},
                       {"limits", ParseJsonText(version.limits_json, json::object())}});
      if (report.contains("report") && report.at("report").is_string()) {
        report["report"] = Bounded(report.at("report").get<std::string>(), kMaxTestReportBytes);
      }
      report["runAt"] = Now();
      version.tests_json = report.dump();
      if (report.value("passed", false)) {
        version.review_checks.push_back("tests");
      } else {
        passed = false;
        version.review_reason = "tests failed";
      }
    }
  }
  version.review_status = passed ? "approved" : "rejected";
  version.reviewed_at = Now();
  if (passed) {
    skill.current_version = version.version;
    skill.blocked_reason.clear();
  }
  skill.updated_at = Now();
  store.SaveSkillsFactorySkill(skill, {version});
  if (passed) {
    MoveChildren(store, skill.id, previous, version.version, runner, revoked);
  }
  return version;
}

void SkillsFactoryService::MoveChildren(naim::ControllerStore& store,
                                        const std::string& parent_id, int from_version,
                                        int to_version, const SkillRunnerCall& runner,
                                        bool revoked) const {
  for (const auto& listed : store.LoadSkillsFactorySkills()) {
    // Read again: an earlier move in this loop can change this skill.
    auto child = store.LoadSkillsFactorySkill(listed.id);
    if (!child || child->current_version <= 0) continue;
    const auto current = store.LoadSkillVersion(child->id, child->current_version);
    if (!current || !current->extends || current->extends->skill_id != parent_id) continue;
    const int pinned = current->extends->version;
    bool matches = pinned == from_version;
    if (!matches && !child->blocked_reason.empty()) {
      // A blocked skill whose parent version is no longer approved moves
      // with any later change of its parent.
      const auto parent_version = store.LoadSkillVersion(parent_id, pinned);
      matches = !parent_version || parent_version->review_status != "approved";
    }
    if (!matches || (to_version > 0 && pinned == to_version)) continue;
    bool moved = false;
    if (to_version > 0) {
      // A version is immutable, so the move is a new version with the same
      // code and the new parent. It must pass the checks and tests again.
      auto next = *current;
      next.version = NextVersion(store, child->id);
      next.extends->version = to_version;
      next.author_json = json{{"createdIn", "cascade"}}.dump();
      next.review_status = "draft";
      next.review_checks.clear();
      next.review_reason.clear();
      next.review_problems_json = "[]";
      next.tests_json = "{}";
      next.created_at = Now();
      next.reviewed_at.clear();
      store.SaveSkillsFactorySkill(*child, {next});
      try {
        moved = Review(store, next, runner, revoked).review_status == "approved";
      } catch (const std::exception& error) {
        // The draft must not wait for a review that nobody starts.
        next.review_status = "rejected";
        next.review_reason = std::string("the cascade review failed: ") + error.what();
        next.reviewed_at = Now();
        store.SaveSkillsFactorySkill(RequireSkill(store, child->id), {next});
      }
    }
    if (!moved && revoked) {
      auto blocked = RequireSkill(store, child->id);
      blocked.blocked_reason = "parent skill '" + parent_id + "' version " +
                               std::to_string(pinned) + " can no longer run";
      blocked.updated_at = Now();
      store.SaveSkillsFactorySkill(blocked);
      // The children of a blocked skill cannot run either.
      MoveChildren(store, blocked.id, blocked.current_version, 0, runner, true);
    }
  }
}

json SkillsFactoryService::ApproveVersion(const std::string& db_path, const std::string& skill_id,
                                          int version, const json& payload) const {
  if (!payload.is_object()) throw std::invalid_argument("the request body must be an object");
  if (payload.contains("plane") && (!payload.at("plane").is_string() ||
                                    payload.at("plane").get_ref<const std::string&>().empty())) {
    throw std::invalid_argument("plane must be a non-empty string");
  }
  // A plane reviews the drafts of its model with its own skill runner.
  const auto runner = payload.contains("plane")
                          ? plane_skill_runner_(db_path, payload.at("plane").get<std::string>())
                          : skill_runner_;
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto record = RequireVersion(store, skill_id, version);
  if (record.review_status != "draft") {
    throw Conflict("only a draft version can be approved; version " + std::to_string(version) +
                   " is " + record.review_status);
  }
  if (RequireSkill(store, skill_id).current_version > version) {
    throw Conflict("a newer version of skill '" + skill_id +
                   "' is current; create a new version instead");
  }
  // The planes read their catalog again even when a cascade step fails.
  const ScopeExit sync([&] { SyncPlanes(store); });
  return SkillVersionJson(Review(store, record, runner));
}

void SkillsFactoryService::SyncPlanes(naim::ControllerStore& store) const {
  // A new current version can also move child skills, so every plane with
  // attached skills reads its catalog again.
  for (const auto& desired_state : store.LoadDesiredStates()) {
    if (desired_state.skills && !desired_state.skills->factory_skill_ids.empty()) {
      // A grant allows one package: the grants of an old package end here.
      PlaneSkillEgressGrantService(nodes_).RevokeOldPackages(store.db_path(),
                                                             desired_state.plane_name);
      plane_mutation_service_.SyncSkillsRuntime(store.db_path(), desired_state);
    }
  }
}

json SkillsFactoryService::RevokeVersion(const std::string& db_path, const std::string& skill_id,
                                         int version, const json& payload) const {
  if (!payload.is_object() || !payload.contains("reason") || !payload.at("reason").is_string() ||
      payload.at("reason").get_ref<const std::string&>().empty() ||
      payload.at("reason").get_ref<const std::string&>().size() > kMaxReasonBytes) {
    throw std::invalid_argument("reason must be a non-empty string of at most 2000 bytes");
  }
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto skill = RequireSkill(store, skill_id);
  auto record = RequireVersion(store, skill_id, version);
  if (record.review_status != "approved") {
    throw Conflict("only an approved version can be revoked; version " + std::to_string(version) +
                   " is " + record.review_status);
  }
  record.review_status = "revoked";
  record.review_reason = payload.at("reason").get<std::string>();
  record.reviewed_at = Now();
  if (skill.current_version == version) {
    // The newest other approved version whose chain can still run.
    int fallback = 0;
    for (const auto& other : store.LoadSkillVersions(skill_id)) {
      if (other.version != version && other.review_status == "approved" &&
          SkillChainProblem(store, other).empty()) {
        fallback = other.version;
      }
    }
    skill.current_version = fallback;
  }
  skill.updated_at = Now();
  store.SaveSkillsFactorySkill(skill, {record});
  const ScopeExit sync([&] { SyncPlanes(store); });
  // Child skills on the revoked version move to the version that now runs.
  // They are blocked when there is none or when their tests fail.
  MoveChildren(store, skill_id, version, skill.current_version, skill_runner_, true);
  return SkillVersionJson(record);
}

json SkillsFactoryService::CreateGroup(const std::string& db_path, const json& payload) const {
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto input = ParseGroupMutationInput(payload, "path");
  store.UpsertSkillsFactoryGroup({input.path, "", ""});
  return json{{"status", "created"}, {"path", input.path}};
}

json SkillsFactoryService::RenameGroup(const std::string& db_path, const json& payload) const {
  const auto from_input = ParseGroupMutationInput(payload, "from_path");
  const auto to_input = ParseGroupMutationInput(payload, "to_path");
  if (from_input.path == to_input.path) {
    return json{{"status", "renamed"}, {"from_path", from_input.path},
                {"to_path", to_input.path}};
  }
  if (to_input.path.starts_with(from_input.path + "/")) {
    throw std::invalid_argument("to_path must not be nested inside from_path");
  }
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto groups = store.LoadSkillsFactoryGroups();
  bool matched_group = std::any_of(groups.begin(), groups.end(), [&](const auto& group) {
    return PathMatchesOrIsDescendant(group.path, from_input.path);
  });
  for (auto skill : store.LoadSkillsFactorySkills()) {
    if (!PathMatchesOrIsDescendant(skill.group_path, from_input.path)) continue;
    matched_group = true;
    skill.group_path = RewriteGroupPathPrefix(skill.group_path, from_input.path, to_input.path);
    store.SaveSkillsFactorySkill(skill);
  }
  if (!matched_group) {
    throw NotFound("group '" + from_input.path + "' not found");
  }
  for (const auto& group : groups) {
    if (PathMatchesOrIsDescendant(group.path, from_input.path)) {
      store.UpsertSkillsFactoryGroup(
          {RewriteGroupPathPrefix(group.path, from_input.path, to_input.path), group.created_at,
           group.updated_at});
    }
  }
  for (const auto& group : groups) {
    if (PathMatchesOrIsDescendant(group.path, from_input.path)) {
      store.DeleteSkillsFactoryGroup(group.path);
    }
  }
  store.UpsertSkillsFactoryGroup({to_input.path, "", ""});
  return json{{"status", "renamed"}, {"from_path", from_input.path}, {"to_path", to_input.path}};
}

json SkillsFactoryService::DeleteGroup(const std::string& db_path, const json& payload) const {
  const auto input = ParseGroupMutationInput(payload, "path");
  std::lock_guard write_lock(SkillsFactoryWriteMutex());
  naim::ControllerStore store(db_path);
  store.Initialize();
  bool matched_group = false;
  for (auto skill : store.LoadSkillsFactorySkills()) {
    if (!PathMatchesOrIsDescendant(skill.group_path, input.path)) continue;
    matched_group = true;
    skill.group_path.clear();
    store.SaveSkillsFactorySkill(skill);
  }
  for (const auto& group : store.LoadSkillsFactoryGroups()) {
    if (!PathMatchesOrIsDescendant(group.path, input.path)) continue;
    matched_group = true;
    store.DeleteSkillsFactoryGroup(group.path);
  }
  if (!matched_group) {
    throw NotFound("group '" + input.path + "' not found");
  }
  return json{{"status", "deleted"}, {"path", input.path}};
}

}  // namespace naim::controller

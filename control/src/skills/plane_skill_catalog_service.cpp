#include "naim/control/plane/plane_state_lock.h"
#include "naim/control/skills/plane_skill_catalog_service.h"

#include <algorithm>
#include <chrono>
#include <optional>
#include <set>
#include <stdexcept>
#include <utility>
#include <vector>

#include "naim/control/skills/skill_version_input.h"
#include "naim/state/desired_state_v2_model_members.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::controller {

namespace {

// The change keeps skills on and changes at most the attached skill list.
// No node state has this list, so the change needs no rollout.
bool OnlySkillListChanged(const naim::DesiredState &current,
                          const naim::DesiredState &next) {
  if (!current.skills.has_value() || !current.skills->enabled ||
      !next.skills.has_value() || !next.skills->enabled) {
    return false;
  }
  auto current_rest = current;
  auto next_rest = next;
  current_rest.skills->factory_skill_ids.clear();
  next_rest.skills->factory_skill_ids.clear();
  return naim::SerializeDesiredStateJson(current_rest) ==
         naim::SerializeDesiredStateJson(next_rest);
}

using nlohmann::json;

std::vector<std::string> UniqueNonEmptyStringArray(const json &payload,
                                                   const std::string &key,
                                                   std::size_t max_count,
                                                   std::size_t max_item_bytes) {
  if (!payload.contains(key) || payload.at(key).is_null()) {
    return {};
  }
  if (!payload.at(key).is_array()) {
    throw std::invalid_argument(key + " must be an array");
  }
  if (payload.at(key).size() > max_count) {
    throw std::invalid_argument(key + " exceeds the item limit");
  }
  std::vector<std::string> result;
  std::set<std::string> seen;
  for (const auto &item : payload.at(key)) {
    if (!item.is_string()) {
      throw std::invalid_argument(key + " items must be strings");
    }
    const std::string value = item.get<std::string>();
    if (value.empty() || value.size() > max_item_bytes) {
      throw std::invalid_argument(
          key + " items must be non-empty and within the size limit");
    }
    if (seen.insert(value).second) {
      result.push_back(value);
    }
  }
  return result;
}

bool IsSha256Hex(const std::string &value) {
  return value.size() == 64 &&
         std::all_of(value.begin(), value.end(), [](char ch) {
           return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
         });
}

// The program effects that a plane binding can allow. The effect none needs
// no permission.
bool IsBindingEffect(const std::string &effect) {
  return effect == "read" || effect == "write" || effect == "network" ||
         effect == "device";
}

bool ContainsSkillId(const std::vector<std::string> &items,
                     const std::string &skill_id) {
  return std::find(items.begin(), items.end(), skill_id) != items.end();
}

bool IsAttached(const naim::DesiredState &desired_state,
                const std::string &skill_id) {
  return desired_state.skills.has_value() &&
         ContainsSkillId(desired_state.skills->factory_skill_ids, skill_id);
}

naim::DesiredState LoadDesiredStateOrThrow(naim::ControllerStore &store,
                                           const std::string &plane_name) {
  auto desired_state = store.LoadDesiredState(plane_name);
  if (!desired_state.has_value()) {
    throw PlaneSkillCatalogService::NotFound("plane '" + plane_name + "' not found");
  }
  return std::move(*desired_state);
}

void RequireAttached(const naim::DesiredState &desired_state,
                     const std::string &plane_name,
                     const std::string &skill_id) {
  if (!IsAttached(desired_state, skill_id)) {
    throw PlaneSkillCatalogService::NotFound("skill '" + skill_id +
                                             "' is not attached to plane '" + plane_name +
                                             "'");
  }
}

// The versions that `current` extends, from the parent to the root.
std::vector<naim::SkillVersionRecord>
LoadChain(naim::ControllerStore &store,
          const std::optional<naim::SkillVersionRecord> &current) {
  std::vector<naim::SkillVersionRecord> chain;
  if (!current.has_value()) {
    return chain;
  }
  auto next = current->extends;
  while (next.has_value() &&
         chain.size() < static_cast<std::size_t>(kMaxChainDepth)) {
    auto parent = store.LoadSkillVersion(next->skill_id, next->version);
    if (!parent.has_value()) {
      break;
    }
    next = parent->extends;
    chain.push_back(std::move(*parent));
  }
  return chain;
}

// The versions that the models of this plane do not use.
json ModelBlocks(naim::ControllerStore &store, const std::string &plane_name,
                 const std::string &skill_id) {
  json blocks = json::array();
  for (const auto &block : store.LoadSkillModelBlocks(std::nullopt, skill_id)) {
    if (block.model_plane == plane_name ||
        block.model_plane.starts_with(plane_name + naim::kModelMemberPlaneSeparator)) {
      blocks.push_back({{"model_plane", block.model_plane},
                        {"version", block.version},
                        {"reason", block.reason},
                        {"created_at", block.created_at}});
    }
  }
  return blocks;
}

// The active device grant of the current package, or null. A program that
// declares egress reads public pages only with an active grant.
json EgressGrant(naim::ControllerStore &store, const std::string &plane_name,
                 const naim::PlaneSkillCatalogRecord &record) {
  if (!record.current.has_value() || record.current->egress_json == "[]") {
    return nullptr;
  }
  const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
  const auto grant = store.LoadActiveSkillEgressGrant(
      plane_name, record.skill.id, record.current->package_sha256, now_ms);
  if (!grant.has_value()) return nullptr;
  return json{{"grant_id", grant->grant_id},
              {"expires_at_ms", grant->expires_at_ms},
              {"issuer_device_id", grant->issuer_device_id},
              {"issuer_principal", grant->issuer_principal}};
}

json PlaneSkillItem(naim::ControllerStore &store, const std::string &plane_name,
                    const naim::PlaneSkillCatalogRecord &record) {
  const auto &skill = record.skill;
  const auto &binding = record.binding;
  json chain = json::array();
  for (const auto &version : LoadChain(store, record.current)) {
    chain.push_back(SkillVersionJson(version));
  }
  std::string updated_at = skill.updated_at;
  if (binding.has_value() && binding->updated_at > updated_at) {
    updated_at = binding->updated_at;
  }
  return json{
      {"id", skill.id},
      {"name", skill.name},
      {"group_path", skill.group_path},
      {"internal", skill.internal},
      {"current_version", skill.current_version},
      {"blocked_reason", skill.blocked_reason},
      {"kind", record.current.has_value() ? record.current->kind : ""},
      {"enabled", !binding.has_value() || binding->enabled},
      {"session_ids",
       binding.has_value() ? json(binding->session_ids) : json::array()},
      {"naim_links",
       binding.has_value() ? json(binding->naim_links) : json::array()},
      {"allowed_effects",
       binding.has_value() ? json(binding->allowed_effects)
                           : json(naim::PlaneSkillBindingRecord{}.allowed_effects)},
      {"model_blocks", ModelBlocks(store, plane_name, skill.id)},
      {"egress_grant", EgressGrant(store, plane_name, record)},
      {"created_at", skill.created_at},
      {"updated_at", updated_at},
      {"current", record.current.has_value() ? SkillVersionJson(*record.current)
                                             : json(nullptr)},
      {"chain", std::move(chain)},
  };
}

json BuildAttachedSkillPayload(naim::ControllerStore &store,
                               const naim::DesiredState &desired_state,
                               const std::string &plane_name,
                               const std::string &skill_id) {
  RequireAttached(desired_state, plane_name, skill_id);
  const auto records = store.LoadPlaneSkillCatalog(plane_name, {skill_id});
  if (records.empty()) {
    throw PlaneSkillCatalogService::NotFound("skill '" + skill_id + "' not found");
  }
  return PlaneSkillItem(store, plane_name, records.front());
}

} // namespace

PlaneSkillCatalogService::PlaneSkillCatalogService(
    PlaneMutationService plane_mutation_service,
    ResolveArtifactsRootFn resolve_artifacts_root)
    : plane_mutation_service_(std::move(plane_mutation_service)),
      resolve_artifacts_root_(std::move(resolve_artifacts_root)) {}

void PlaneSkillCatalogService::PersistDesiredState(
    const std::string &db_path, const naim::DesiredState &desired_state,
    const std::string &fallback_artifacts_root,
    const std::string &source_label) const {
  // A change of only the attached skills keeps the generation: else each
  // skill that a model creates leaves the plane with a staged change that
  // waits for a restart. The skills runtime reads the catalog at its sync.
  {
    naim::ControllerStore store(db_path);
    store.Initialize();
    const auto current = store.LoadDesiredState(desired_state.plane_name);
    const auto plane = store.LoadPlane(desired_state.plane_name);
    if (current.has_value() && plane.has_value() && plane->generation > 0 &&
        OnlySkillListChanged(*current, desired_state)) {
      store.ReplaceDesiredState(desired_state, plane->generation,
                                plane->rebalance_iteration);
      store.AppendEvent(naim::EventRecord{
          0, desired_state.plane_name, "", "", std::nullopt, std::nullopt, "plane",
          "skills-updated", "info",
          "updated the attached skills; the generation and the runtime stay",
          json{{"source", source_label}, {"generation", plane->generation}}.dump(), ""});
      plane_mutation_service_.SyncSkillsRuntime(db_path, desired_state);
      return;
    }
  }
  const std::string artifacts_root = resolve_artifacts_root_(
      db_path, desired_state.plane_name, fallback_artifacts_root);
  const auto result = plane_mutation_service_.ExecuteUpsertPlaneStateAction(
      db_path, naim::SerializeDesiredStateJson(desired_state), artifacts_root,
      desired_state.plane_name, source_label);
  if (result.exit_code != 0) {
    throw std::runtime_error(result.output.empty()
                                 ? "failed to persist plane desired state"
                                 : result.output);
  }
}

nlohmann::json PlaneSkillCatalogService::BuildListPayload(
    const std::string &db_path, const std::string &plane_name) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto desired_state = LoadDesiredStateOrThrow(store, plane_name);
  json skills = json::array();
  if (desired_state.skills.has_value()) {
    for (const auto &record : store.LoadPlaneSkillCatalog(
             plane_name, desired_state.skills->factory_skill_ids)) {
      skills.push_back(PlaneSkillItem(store, plane_name, record));
    }
  }
  return json{{"skills", std::move(skills)}};
}

nlohmann::json
PlaneSkillCatalogService::BuildSkillPayload(const std::string &db_path,
                                            const std::string &plane_name,
                                            const std::string &skill_id) const {
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto desired_state = LoadDesiredStateOrThrow(store, plane_name);
  return BuildAttachedSkillPayload(store, desired_state, plane_name, skill_id);
}

nlohmann::json PlaneSkillCatalogService::AttachSkill(
    const std::string &db_path, const std::string &plane_name,
    const std::string &skill_id, const std::string &fallback_artifacts_root,
    const std::optional<std::vector<std::string>> &allowed_effects) const {
  const PlaneStateLock lock(db_path, plane_name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  // LoadDesiredStateOrThrow also refuses a plane without its plane record.
  const auto desired_state = LoadDesiredStateOrThrow(store, plane_name);
  if (desired_state.plane_mode != naim::PlaneMode::Llm) {
    throw std::runtime_error("skills are available only for llm planes");
  }
  if (!store.LoadSkillsFactorySkill(skill_id).has_value()) {
    throw PlaneSkillCatalogService::NotFound("skill '" + skill_id + "' not found");
  }
  if (IsAttached(desired_state, skill_id)) {
    return BuildAttachedSkillPayload(store, desired_state, plane_name,
                                     skill_id);
  }

  naim::PlaneSkillBindingRecord binding;
  binding.plane_name = plane_name;
  binding.skill_id = skill_id;
  binding.enabled = true;
  if (allowed_effects.has_value()) {
    binding.allowed_effects = *allowed_effects;
  }
  store.UpsertPlaneSkillBinding(binding);

  auto next_state = desired_state;
  if (!next_state.skills.has_value()) {
    next_state.skills = naim::SkillsSettings{};
  }
  next_state.skills->enabled = true;
  next_state.skills->factory_skill_ids.push_back(skill_id);
  try {
    PersistDesiredState(db_path, next_state, fallback_artifacts_root,
                        "plane-skills:attach");
  } catch (...) {
    store.DeletePlaneSkillBinding(plane_name, skill_id);
    throw;
  }
  return BuildSkillPayload(db_path, plane_name, skill_id);
}

nlohmann::json PlaneSkillCatalogService::UpdateBinding(
    const std::string &db_path, const std::string &plane_name,
    const std::string &skill_id, const nlohmann::json &payload,
    const std::string &fallback_artifacts_root) const {
  if (!payload.is_object()) {
    throw std::invalid_argument("request body must be a JSON object");
  }
  for (const auto &[key, value] : payload.items()) {
    (void)value;
    if (key != "enabled" && key != "session_ids" && key != "naim_links" &&
        key != "allowed_effects") {
      throw std::invalid_argument(
          "field '" + key +
          "' is not a plane binding field; change skills in the Skills Factory");
    }
  }
  if (payload.contains("enabled") && !payload.at("enabled").is_boolean()) {
    throw std::invalid_argument("enabled must be a boolean");
  }
  const auto session_ids =
      UniqueNonEmptyStringArray(payload, "session_ids", 64, 256);
  const auto naim_links =
      UniqueNonEmptyStringArray(payload, "naim_links", 64, 1024);
  if (payload.contains("allowed_effects") &&
      !payload.at("allowed_effects").is_array()) {
    throw std::invalid_argument("allowed_effects must be an array");
  }
  auto allowed_effects =
      UniqueNonEmptyStringArray(payload, "allowed_effects", 4, 16);
  for (const auto &effect : allowed_effects) {
    if (!IsBindingEffect(effect)) {
      throw std::invalid_argument(
          "allowed_effects items must be read, write, network or device");
    }
  }
  std::sort(allowed_effects.begin(), allowed_effects.end());

  const PlaneStateLock lock(db_path, plane_name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto desired_state = LoadDesiredStateOrThrow(store, plane_name);
  if (!desired_state.skills.has_value() || !desired_state.skills->enabled) {
    throw std::runtime_error("skills are not enabled for this plane");
  }
  RequireAttached(desired_state, plane_name, skill_id);

  auto binding = store.LoadPlaneSkillBinding(plane_name, skill_id)
                     .value_or(naim::PlaneSkillBindingRecord{});
  binding.plane_name = plane_name;
  binding.skill_id = skill_id;
  if (payload.contains("enabled")) {
    binding.enabled = payload.at("enabled").get<bool>();
  }
  if (payload.contains("session_ids")) {
    binding.session_ids = session_ids;
  }
  if (payload.contains("naim_links")) {
    binding.naim_links = naim_links;
  }
  if (payload.contains("allowed_effects")) {
    binding.allowed_effects = allowed_effects;
  }
  store.UpsertPlaneSkillBinding(binding);

  // The store of the unchanged desired state makes the skills runtime sync.
  PersistDesiredState(db_path, desired_state, fallback_artifacts_root,
                      "plane-skills:patch");
  return BuildSkillPayload(db_path, plane_name, skill_id);
}

nlohmann::json PlaneSkillCatalogService::DetachSkill(
    const std::string &db_path, const std::string &plane_name,
    const std::string &skill_id,
    const std::string &fallback_artifacts_root) const {
  const PlaneStateLock lock(db_path, plane_name);
  naim::ControllerStore store(db_path);
  store.Initialize();
  auto next_state = LoadDesiredStateOrThrow(store, plane_name);
  RequireAttached(next_state, plane_name, skill_id);

  auto &skill_ids = next_state.skills->factory_skill_ids;
  skill_ids.erase(std::remove(skill_ids.begin(), skill_ids.end(), skill_id),
                  skill_ids.end());
  store.DeletePlaneSkillBinding(plane_name, skill_id);
  PersistDesiredState(db_path, next_state, fallback_artifacts_root,
                      "plane-skills:detach");
  return json{
      {"status", "deleted"},
      {"plane_name", plane_name},
      {"skill_id", skill_id},
  };
}

std::string PlaneSkillCatalogService::LoadPackageBlob(
    const std::string &db_path, const std::string &plane_name,
    const std::string &sha256) const {
  if (!IsSha256Hex(sha256)) {
    throw std::invalid_argument(
        "package sha256 must be 64 lowercase hexadecimal characters");
  }
  naim::ControllerStore store(db_path);
  store.Initialize();
  const auto desired_state = LoadDesiredStateOrThrow(store, plane_name);
  bool in_scope = false;
  if (desired_state.skills.has_value()) {
    for (const auto &record : store.LoadPlaneSkillCatalog(
             plane_name, desired_state.skills->factory_skill_ids)) {
      if (!record.current.has_value()) {
        continue;
      }
      if (record.current->package_sha256 == sha256) {
        in_scope = true;
        break;
      }
      for (const auto &version : LoadChain(store, record.current)) {
        if (version.package_sha256 == sha256) {
          in_scope = true;
          break;
        }
      }
      if (in_scope) {
        break;
      }
    }
  }
  const auto blob =
      in_scope ? store.LoadSkillPackage(sha256) : std::optional<naim::SkillPackageBlob>{};
  if (!blob.has_value()) {
    throw PlaneSkillCatalogService::NotFound("package '" + sha256 +
                                             "' not found for plane '" + plane_name + "'");
  }
  return blob->content;
}

} // namespace naim::controller

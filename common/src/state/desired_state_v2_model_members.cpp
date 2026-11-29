#include "naim/state/desired_state_v2_model_members.h"

#include <array>
#include <stdexcept>

namespace naim {
namespace {

using nlohmann::json;

// Blocks that a member plane does not run: they belong to the parent plane.
constexpr std::array<const char*, 7> kParentOnlyBlocks{
    "models", "app", "apps", "skills", "hooks", "browsing", "parent_plane"};
constexpr std::array<const char*, 3> kParentOnlyFeatures{
    "voice_listener", "voice_maker", "maglev_service"};
constexpr std::array<const char*, 5> kMergedBlocks{
    "runtime", "infer", "worker", "placement", "network"};

}  // namespace

std::string ModelMemberPlaneName(const std::string& parent_plane, const std::string& model_name) {
  return parent_plane + kModelMemberPlaneSeparator + model_name;
}

std::vector<std::string> ModelMemberNames(const json& parent_v2) {
  std::vector<std::string> names;
  if (!parent_v2.contains("models") || !parent_v2.at("models").is_array())
    return names;
  for (const auto& entry : parent_v2.at("models"))
    names.push_back(entry.value("name", std::string{}));
  return names;
}

std::vector<json> DeriveModelMemberDesiredStatesV2(const json& parent_v2) {
  std::vector<json> members;
  if (!parent_v2.contains("models") || !parent_v2.at("models").is_array())
    return members;
  const auto parent_name = parent_v2.at("plane_name").get<std::string>();
  json base = parent_v2;
  for (const auto* block : kParentOnlyBlocks)
    base.erase(block);
  if (base.contains("features") && base.at("features").is_object()) {
    for (const auto* feature : kParentOnlyFeatures)
      base["features"].erase(feature);
    // A secured parent keeps its members protected without the connection.
    if (base["features"].contains("secured_connection")) {
      if (base["features"]["secured_connection"].value("enabled", false))
        base["protected"] = true;
      base["features"].erase("secured_connection");
    }
  }
  if (base.contains("resources") && base.at("resources").is_object()) {
    json resources = json::object();
    if (base["resources"].contains("worker"))
      resources["worker"] = base["resources"]["worker"];
    base["resources"] = resources;
  }
  for (const auto& entry : parent_v2.at("models")) {
    json member = base;
    const auto name = entry.at("name").get<std::string>();
    member["plane_name"] = ModelMemberPlaneName(parent_name, name);
    member["parent_plane"] = parent_name;
    member["model"] = entry.at("model");
    for (const auto* block : kMergedBlocks) {
      if (!entry.contains(block))
        continue;
      if (!member.contains(block) || !member.at(block).is_object())
        member[block] = json::object();
      member[block].merge_patch(entry.at(block));
    }
    if (entry.contains("resources") && entry.at("resources").contains("worker")) {
      if (!member.contains("resources"))
        member["resources"] = json::object();
      if (!member["resources"].contains("worker"))
        member["resources"]["worker"] = json::object();
      member["resources"]["worker"].merge_patch(entry.at("resources").at("worker"));
    }
    members.push_back(std::move(member));
  }
  return members;
}

std::string ResolveModelMemberPlane(const DesiredState& parent, const json& request_payload) {
  if (parent.model_members_json.empty())
    return {};
  const auto models = json::parse(parent.model_members_json);
  const auto member_plane = [&](const std::string& model_name) -> std::string {
    if (model_name.empty() || model_name == kPrimaryPlaneModelName)
      return {};
    for (const auto& entry : models)
      if (entry.value("name", std::string{}) == model_name)
        return ModelMemberPlaneName(parent.plane_name, model_name);
    throw std::invalid_argument("unknown plane model '" + model_name + "'");
  };
  if (request_payload.is_object() && request_payload.contains("interaction_profile") &&
      request_payload.at("interaction_profile").is_string() && parent.interaction.has_value()) {
    const auto& profiles = parent.interaction->profiles;
    const auto found = profiles.find(request_payload.at("interaction_profile").get<std::string>());
    if (found != profiles.end())
      return member_plane(found->second.model);
  }
  if (request_payload.is_object() && request_payload.contains("model") &&
      request_payload.at("model").is_string()) {
    const auto requested = request_payload.at("model").get<std::string>();
    for (const auto& entry : models) {
      const auto served = entry.at("model").value("served_model_name", std::string{});
      if (requested == served || requested == entry.value("name", std::string{}))
        return ModelMemberPlaneName(parent.plane_name, entry.at("name").get<std::string>());
    }
  }
  return {};
}

}  // namespace naim

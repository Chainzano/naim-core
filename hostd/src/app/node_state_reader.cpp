#include "naim/host/app/node_state_reader.h"

#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

#include "naim/host/app/hostd_desired_state_display_support.h"
#include "naim/planning/execution_plan.h"
#include "naim/runtime/runtime_status.h"
#include "naim/state/plane_runtime_token.h"
#include "naim/state/sqlite_store.h"
#include "naim/state/state_json.h"

namespace naim::hostd {

using nlohmann::json;

namespace {

json NumberOrNull(const std::optional<int>& value) { return value ? json(*value) : json(); }

}  // namespace

NodeStateReader::NodeStateReader(std::string node_name, std::string state_root)
    : node_name_(std::move(node_name)),
      state_root_(std::move(state_root)),
      repository_(state_path_support_),
      runtime_support_(path_support_, repository_, telemetry_support_) {}

json NodeStateReader::Applied() const {
  auto state = repository_.LoadLocalAppliedState(state_root_, node_name_);
  if (state) {
    RemovePlaneRuntimeToken(&*state);
  }
  return {{"node", node_name_},
          {"state_path", state_path_support_.LocalStatePath(state_root_, node_name_)},
          {"applied_generation",
           NumberOrNull(repository_.LoadLocalAppliedGeneration(state_root_, node_name_))},
          {"state", state ? json::parse(SerializeDesiredStateJson(*state)) : json()}};
}

json NodeStateReader::Runtime() const {
  const auto status = repository_.LoadLocalAppliedState(state_root_, node_name_)
                          ? runtime_support_.LoadLocalRuntimeStatus(state_root_, node_name_)
                          : std::nullopt;
  return {{"node", node_name_},
          {"state_path", state_path_support_.LocalStatePath(state_root_, node_name_)},
          {"runtime_status", status ? json::parse(SerializeRuntimeStatusJson(*status)) : json()}};
}

json NodeStateReader::Plan(const std::string& db_path,
                           const std::string& artifacts_root,
                           const std::string& storage_root,
                           const std::optional<std::string>& runtime_root) const {
  ControllerStore store(db_path);
  store.Initialize();
  const auto wanted = store.LoadDesiredState();
  if (!wanted) {
    throw std::runtime_error("no desired state found in db '" + db_path + "'");
  }
  const auto state = SliceDesiredStateForNode(
      path_support_.RebaseStateForRuntimeRoot(*wanted, storage_root, runtime_root), node_name_);
  const auto node = repository_.RequireSingleNodeName(state);
  const auto applied = repository_.LoadLocalAppliedState(state_root_, node, state.plane_name);
  const auto plan = HostdDesiredStateDisplaySupport::ResolveNodeExecutionPlan(
      BuildNodeExecutionPlans(applied, state, artifacts_root), applied, state, node,
      artifacts_root);
  auto operations = json::array();
  for (const auto& operation : plan.operations) {
    operations.push_back({{"kind", ToString(operation.kind)},
                          {"target", operation.target},
                          {"details", operation.details}});
  }
  return {{"node", node},
          {"plane", plan.plane_name},
          {"state_path",
           state_path_support_.LocalPlaneStatePath(state_root_, node, state.plane_name)},
          {"desired_generation", NumberOrNull(store.LoadDesiredGeneration())},
          {"applied_generation", NumberOrNull(repository_.LoadLocalAppliedGeneration(
                                     state_root_, node, state.plane_name))},
          {"compose_file", plan.compose_file_path},
          {"operations", std::move(operations)}};
}

}  // namespace naim::hostd

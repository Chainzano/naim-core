#include "naim/control/delegation/delegated_tasks.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <utility>

#include "naim/http/peer_controller_client.h"
#include "naim/planning/node_load.h"
#include "naim/planning/node_snapshot_exchange.h"

namespace naim::controller {

using nlohmann::json;

DelegatedTasks::DelegatedTasks(const std::string& database, const LocalController& controller,
                               const TelemetryLiveStore& telemetry)
    : profiles_(database),
      executor_(database, profiles_, controller, telemetry),
      telemetry_(telemetry),
      peer_loads_(std::make_unique<naim::NodeLoadRegistry>()),
      tasks_(database + ".delegation",
             {[this](const std::string& operation) { return executor_.Capabilities(operation); },
              [this](const json&, const json& capability,
                     const TaskDelegation::Cancelled& cancelled) {
                executor_.Prepare(capability, cancelled);
              },
              [this](const json& task, const json& capability, const TaskDelegation::Emit& emit,
                     const TaskDelegation::Cancelled& cancelled) {
                return executor_.Execute(task, capability, emit, cancelled);
              },
              // The controller's own per-node load report, attached to the
              // capabilities response as the ADDITIVE `node_load_report`
              // field. Unset or non-object -> the peer behaves as an old
              // peer and the consumer keeps its controller-level fallback.
              [this] { return NodeLoadReport(); },
              [this](int user_id, const json& capability) {
                return profiles_.PermitsCapability(user_id, capability);
              }},
             [](const std::string& endpoint, const json& envelope) {
               return PeerControllerClient::Send(endpoint, PeerControllerClient::kDelegationPath,
                                                 envelope, 2000);
             },
             /*clock=*/{}, peer_loads_.get()) {}

json DelegatedTasks::NodeLoadReport() {
  // Self-report for the per-node load exchange: one node — this
  // controller itself, named by its own routing identity (the delegation
  // fingerprint, the name its consumers know it by) — carrying the same
  // fleet aggregate the capabilities derive available_slots from.
  // observed_at_ms is on THIS controller's clock; the consumer
  // sanity-checks it against its own before trusting it.
  const naim::NodeLoadSnapshot self = naim::ToNodeLoadSnapshot(
      telemetry_.BuildTotalWorkload(),
      /*node_name=*/std::string{},
      /*observed_at_ms=*/0);
  naim::PeerNodeLoadReport report;
  report.controller_name = tasks_.Identity().at("fingerprint").get<std::string>();
  naim::PeerNodeLoad load;
  // The report names the controller's gossip identity when the wiring set
  // one (the L2 snapshot source keys peers by that name); otherwise its
  // delegation fingerprint.
  load.node_name = self_report_node_name_.empty() ? report.controller_name
                                                  : self_report_node_name_;
  load.cpu = self.cpu;
  load.gpu = self.gpu;
  load.disk = self.disk;
  load.min = self.min;
  load.max = self.max;
  load.observed_at_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count();
  report.nodes.push_back(load);
  return naim::SerializePeerNodeLoadReport(report);
}

json DelegatedTasks::List(const std::string& owner) {
  auto tasks = tasks_.List(owner);
  // The label comes from the approved peer registry, never from the task.
  std::map<std::string, std::string> labels;
  for (const auto& entry : tasks_.Peers()) {
    if (entry.value("active", false)) {
      const auto& approval = entry.at("approval");
      labels[approval.at("identity").at("fingerprint").get<std::string>()] =
          PeerLabel(approval.at("endpoint").get<std::string>());
    }
  }
  for (auto& task : tasks) {
    const auto peer = task.at("peer").get<std::string>();
    const bool delegated = !peer.empty() && peer != "local";
    const auto found = labels.find(peer);
    task["peer_label"] = !delegated              ? peer
                         : found != labels.end() ? found->second
                                                 : peer.substr(0, 12);
    task["delegated"] = delegated;
  }
  return tasks;
}

ServiceResult DelegatedTasks::Submit(const std::string& owner, int user_id, const json& request) {
  const std::int64_t now = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
  const auto task = TaskDelegation::ValidateTask(request, now);
  if (!profiles_.Permits(user_id, task)) {
    return ServiceResult{ServiceOutcome::Forbidden,
                         json{{"error", "task_operation_not_granted"}}};
  }
  auto state = tasks_.Submit(owner, user_id, task);
  if (state.contains("id")) {
    state["execution_id"] = state.at("id");
  }
  state["id"] = task.at("id");
  return ServiceResult{
      state.contains("error") ? ServiceOutcome::Conflict : ServiceOutcome::Accepted, state};
}

json DelegatedTasks::ApprovePeer(json approval) {
  approval["endpoint"] = PeerControllerClient::Endpoint(approval.at("endpoint"));
  return tasks_.Approve(approval);
}

// "http://10.0.0.5:8181/..." gives "10.0.0.5:8181". A text that is no endpoint
// gives an empty label, and the UI shows the fingerprint of the peer.
std::string DelegatedTasks::PeerLabel(const std::string& endpoint) {
  const auto scheme = endpoint.find("://");
  const std::size_t begin = scheme == std::string::npos ? 0 : scheme + 3;
  const std::size_t end = std::min(endpoint.find('/', begin), endpoint.size());
  return end <= begin ? std::string{} : endpoint.substr(begin, end - begin);
}

}  // namespace naim::controller

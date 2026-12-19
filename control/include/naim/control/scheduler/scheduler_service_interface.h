#pragma once

#include <optional>
#include <string>

namespace naim::controller {

class ISchedulerService {
 public:
  virtual ~ISchedulerService() = default;

  virtual int ShowRolloutActions(
      const std::optional<std::string>& node_name,
      const std::optional<std::string>& plane_name) const = 0;
  virtual int ShowRebalancePlan(
      const std::optional<std::string>& node_name,
      const std::optional<std::string>& plane_name) const = 0;
  virtual int ShowEvents(
      const std::optional<std::string>& plane_name,
      const std::optional<std::string>& node_name,
      const std::optional<std::string>& worker_name,
      const std::optional<std::string>& category,
      int limit) const = 0;
  virtual int ApplyRebalanceProposal(std::ostream& out, const std::string& worker_name) const = 0;
  virtual int ReconcileRebalanceProposals(std::ostream& out) const = 0;
  virtual int SchedulerTick(std::ostream& out) const = 0;
  virtual int SetRolloutActionStatus(
      std::ostream& out,
      int action_id,
      const std::string& requested_status,
      const std::optional<std::string>& message) const = 0;
  virtual int EnqueueRolloutEviction(std::ostream& out, int action_id) const = 0;
  virtual int ReconcileRolloutActions(std::ostream& out) const = 0;
  virtual int ApplyReadyRolloutAction(std::ostream& out, int action_id) const = 0;
};

}  // namespace naim::controller

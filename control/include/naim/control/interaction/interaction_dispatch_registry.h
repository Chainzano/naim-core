#pragma once

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "naim/control/interaction/interaction_dispatch_queue.h"
#include "naim/state/models.h"

namespace naim { class ControllerStore; }

namespace naim::controller {

// Each plane, including a model member, has its own queue. The queues share
// scheduling state for the physical resources on which the models run.
class InteractionDispatchRegistry final {
 public:
  static InteractionDispatchRegistry& Instance();

  // The queue of the plane, or nullptr when its dispatch is off.
  std::shared_ptr<InteractionDispatchQueue> ForPlane(const naim::DesiredState& state);
  // The most recently configured queue of the plane, or nullptr if off or unknown.
  std::shared_ptr<InteractionDispatchQueue> Find(const std::string& plane_name) const;
  static bool ReplicaReservationsEnabled();
  static InteractionDispatchQueue::AdmissionCheck ReplicaAdmission(
      const DesiredState& state, const std::string& db_path, const std::string& request_id);
  static InteractionDispatchQueue::AdmissionCheck ImageAdmission(
      const DesiredState& state, const std::string& app, const std::string& db_path,
      const std::string& request_id);
  static std::vector<std::string> ModelDevices(const DesiredState& state);
  static std::vector<std::string> InstanceDevices(const DesiredState& state,
                                                  InstanceRole role, const std::string& app = {});
  static void RequireCurrentGeneration(const ControllerStore& store, const std::string& plane,
                                       int generation);
  std::string ReserveReplica(
      const std::shared_ptr<InteractionDispatchQueue::Permit>& permit,
      const DesiredState& state, const std::string& db_path, int generation,
      std::chrono::steady_clock::time_point deadline, std::string* excluded = nullptr,
      std::string request_id = {});
  // Returns an HTTP status. No placement is exposed to the caller.
  int BindReplica(const std::string& capability, const std::string& plane,
                  const std::string& db_path, const std::string& replica,
                  const std::string& nonce = {}, const std::string& digest = {});
  int ClaimReplica(const std::string& capability, const std::string& plane,
                   const std::string& db_path, const std::string& replica,
                   const std::string& nonce, const std::string& digest);

  bool IsDisabled(const std::string& plane_name) const;
  static bool IsModelApp(const std::string& method, const std::string& path);
  static bool IsImageGeneration(const std::string& method, const std::string& path);
  std::shared_ptr<InteractionDispatchQueue> ForImageApp(const DesiredState& state,
                                                       const std::string& name);
  std::shared_ptr<InteractionDispatchQueue> ForVoice(const DesiredState& state,
                                                     InstanceRole role);
  static bool IsVoiceWork(InstanceRole role, const std::string& method,
                          const std::string& path);

  static InteractionDispatchMode ParseMode(const std::string& mode);

 private:
  std::shared_ptr<InteractionDispatchQueue> ConfigureLane(
      const std::string& key, InteractionDispatchMode mode, int capacity,
      std::vector<std::string> resources, const std::string& plane,
      bool plane_wide_idle = false,
      std::map<std::string, double> device_weights = {});
  struct ReplicaReservation {
    std::weak_ptr<InteractionDispatchQueue::Permit> permit;
    std::string plane;
    std::string db_path;
    int generation;
    bool observe;
    std::chrono::steady_clock::time_point expires;
    std::map<std::string, std::vector<std::string>> replicas;
    std::string replica;
    std::string nonce;
    std::string digest;
    std::string request_id;
  };
  mutable std::mutex mutex_;
  std::shared_ptr<InteractionDispatchQueue::Domain> domain_ =
      std::make_shared<InteractionDispatchQueue::Domain>();
  std::map<std::string, std::shared_ptr<InteractionDispatchQueue>> queues_;
  std::mutex reservations_mutex_;
  std::map<std::string, ReplicaReservation> reservations_;
};

}  // namespace naim::controller

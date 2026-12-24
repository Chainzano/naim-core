#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace naim {
class NodeLoadRegistry;
}

namespace naim::controller {

class TaskDelegationError : public std::runtime_error {
public:
  TaskDelegationError(std::string code, const std::string &message);
  const std::string &code() const { return code_; }

private:
  std::string code_;
};

// The wire contract contains an operation and input, never an HTTP destination,
// an account token, a desired state, or a request to change another plane.
class TaskDelegation final {
public:
  using Json = nlohmann::json;
  using Clock = std::function<std::int64_t()>;
  using Exchange = std::function<Json(const std::string &, const Json &)>;
  using Emit = std::function<bool(const Json &)>;
  using Cancelled = std::function<bool()>;
  struct Adapter {
    // Returned capabilities are local observations, not sender claims. Each
    // runtime has a stable ID shared by all operations using that resource.
    std::function<Json(const std::string &)> capabilities;
    std::function<void(const Json &, const Json &, const Cancelled &)> prepare;
    std::function<Json(const Json &, const Json &, const Emit &,
                       const Cancelled &)>
        execute;
    // Optional: the controller's own per-node load report,
    // attached to the capabilities response as the ADDITIVE
    // `node_load_report` field. Unset or returning a non-object -> the
    // field is not sent, so the peer behaves as an old (pre-exchange)
    // peer and the consumer keeps its controller-level fallback.
    std::function<Json()> node_load_report;
    // The local authenticated user must have permission for this capability.
    std::function<bool(int user_id, const Json &capability)> permits;
  };

  TaskDelegation(const std::string &database, Adapter adapter,
                 Exchange exchange, Clock clock = {},
                 naim::NodeLoadRegistry *peer_loads = nullptr);
  ~TaskDelegation();
  void Shutdown();
  TaskDelegation(const TaskDelegation &) = delete;
  TaskDelegation &operator=(const TaskDelegation &) = delete;

  Json Identity();
  Json Approve(const Json &approval);
  Json Peers();
  void Revoke(const std::string &fingerprint);
  Json Seal(const std::string &fingerprint, const Json &payload,
            const std::string &request_nonce = {});
  Json Receive(const Json &envelope);
  // Open a sealed planning message only for its intended route and reply.
  Json OpenPlanningMessage(const Json &envelope, const std::string &path,
                           const std::string &request_nonce = {});
  Json PlanningPeer(const std::string &endpoint);


  // The local authenticated caller supplies the owner and user ID.
  Json Submit(const std::string &owner, int user_id, const Json &request);
  Json Read(const std::string &owner, const std::string &id,
            std::int64_t after = 0);
  // Owner-scoped journal view of submitted tasks. Local storage only: the
  // phase is the last observed receipt and never a live peer probe, so this
  // cannot stall on an unreachable executor. The peer field names the
  // executor ("local" or an approved fingerprint; empty while dispatching).
  Json List(const std::string &owner);
  Json Cancel(const std::string &owner, const std::string &id);
  Json Interrupted();
  // Local administrator action after the backend stop has been checked.
  // This method is never exposed through the peer exchange protocol.
  Json ConfirmStopped(const std::string &peer, const std::string &id,
                      const std::string &actor);

  // Resolve a report name from the locally configured endpoint before use.
  void SetPlanningNameResolver(std::function<std::string(const std::string &)> resolver) {
    planning_name_ = std::move(resolver);
  }

  // The leader may only change the order of the already approved peers.
  void SetLeaderPairingResolver(std::function<Json(const Json &)> resolver);

  static Json ValidateTask(const Json &request, std::int64_t now);
  static bool Fits(const Json &task, const Json &capability);

private:
  Json Peer(const std::string &fingerprint);
  Json Open(const Json &envelope, const std::string &request_nonce = {});
  Json Call(const std::string &fingerprint, const Json &payload);
  Json Handle(const std::string &peer, const Json &policy, const Json &payload);
  Json Reserve(const std::string &peer, const Json &policy, const Json &task,
               int requester_user_id = 0);
  bool LocalUserPermits(int user_id, const Json &capability) const;
  // Records the peer's additive per-node load report: parses,
  // validates and stores the ACCEPTED claims in peer_loads_ (keyed by
  // node name); parse failures, report-level rejections and per-node
  // rejections are logged and dropped — they never crash and never
  // influence the legacy capabilities decision.
  void RecordPeerNodeLoadReport(const std::string &peer, const Json &raw);
  Json State(const std::string &peer, const std::string &id,
             std::int64_t after);
  Json Start(const std::string &peer, const std::string &id);
  bool IsCancelled(const std::string &peer, const std::string &id);
  bool AddEvent(const std::string &peer, const std::string &id,
                const Json &event);
  void Finish(const std::string &peer, const std::string &id,
              const std::string &phase, const Json &result);
  std::string PrivateKey();
  Json LocalState(const std::string &owner, const std::string &id);

  std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db_{nullptr,
                                                         sqlite3_close};
  Adapter adapter_;
  Exchange exchange_;
  Clock clock_;
  // Optional registry the ACCEPTED peer load reports are recorded into
  // null -> the additive field is ignored (old consumer).
  naim::NodeLoadRegistry *peer_loads_{nullptr};
  std::function<std::string(const std::string &)> planning_name_;
  // Optional leader-proposed pairing resolver (see SetLeaderPairingResolver).
  std::function<Json(const Json &)> leader_pairing_resolver_;
  std::recursive_mutex mutex_;
  std::atomic<bool> stopping_{false};
  struct Worker {
    std::shared_ptr<std::atomic<bool>> done;
    std::jthread thread;
  };
  std::vector<Worker> workers_;
};

} // namespace naim::controller

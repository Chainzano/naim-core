#pragma once

#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <string>

#include "naim/control/office/office_transport.h"
#include "naim/control/office/plane_office_turn.h"

namespace naim::controller {

// The office turn of one model call of a plane-scoped service. The request
// names the role in `x-naim-office-role` and the title of the turn in
// `x-naim-office-task`. The turn keeps its office transport while it lives.
class PlaneOfficeCallTurn final {
 public:
  using TransportFactory = std::function<std::unique_ptr<OfficeTransport>()>;

  // Returns null when the request has no office role. Otherwise waits for the
  // turn of the role. Throws OfficeTurnError when the caller is not a
  // plane-scoped service, the role name is not valid, or the office refuses
  // or gives no turn in `wait_limit`.
  static std::unique_ptr<PlaneOfficeCallTurn> Take(
      const std::map<std::string, std::string>& headers,
      const std::string& owner_kind,
      const std::string& request_id,
      const std::string& origin,
      std::chrono::milliseconds wait_limit,
      const TransportFactory& transport);

  void Finish(bool ok, const std::string& reason) { turn_->Finish(ok, reason); }
  bool active() const { return turn_->active(); }

 private:
  PlaneOfficeCallTurn(std::unique_ptr<OfficeTransport> transport,
                      const OfficeTurnRequest& request,
                      std::chrono::milliseconds wait_limit);

  // The transport is destroyed after the turn, which uses it to the end.
  std::unique_ptr<OfficeTransport> transport_;
  std::unique_ptr<PlaneOfficeTurn> turn_;
};

}  // namespace naim::controller

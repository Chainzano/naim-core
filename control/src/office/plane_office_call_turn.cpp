#include "naim/control/office/plane_office_call_turn.h"

#include <utility>

namespace naim::controller {

std::unique_ptr<PlaneOfficeCallTurn> PlaneOfficeCallTurn::Take(
    const std::map<std::string, std::string>& headers,
    const std::string& owner_kind,
    const std::string& request_id,
    const std::string& origin,
    std::chrono::milliseconds wait_limit,
    const TransportFactory& transport) {
  const auto role = headers.find("x-naim-office-role");
  if (role == headers.end()) {
    return nullptr;
  }
  if (!PlaneOfficeTurn::ServiceCaller(owner_kind) ||
      PlaneOfficeTurn::NormalizeRole(role->second).empty()) {
    throw OfficeTurnError(400, "invalid_office_role",
                          "an office role needs a call of a plane-scoped service and a role name",
                          false);
  }
  const auto task = headers.find("x-naim-office-task");
  const auto title =
      task == headers.end() ? std::string() : PlaneOfficeTurn::CleanText(task->second, 200);
  return std::unique_ptr<PlaneOfficeCallTurn>(new PlaneOfficeCallTurn(
      transport(),
      OfficeTurnRequest{role->second, title.empty() ? request_id : title, origin},
      wait_limit));
}

PlaneOfficeCallTurn::PlaneOfficeCallTurn(std::unique_ptr<OfficeTransport> transport,
                                         const OfficeTurnRequest& request,
                                         std::chrono::milliseconds wait_limit)
    : transport_(std::move(transport)),
      turn_(std::make_unique<PlaneOfficeTurn>(*transport_, request, wait_limit)) {}

}  // namespace naim::controller

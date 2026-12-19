#pragma once

#include <functional>
#include <string>

#include <nlohmann/json.hpp>

#include "naim/control/infra/service_result.h"
#include "naim/control/plane/plane_mutation_service.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// Changes of the office section in the desired state of a plane. The read,
// the change and the save are one step. The office uses the change after the
// next start of the plane.
class PlaneOfficeSettingsService final {
 public:
  // Asks the office of the plane for GET /roles.
  using LoadOfficeRolesFn =
      std::function<HttpResponse(const std::string& db_path, const std::string& plane_name)>;

  explicit PlaneOfficeSettingsService(const PlaneMutationService& planes);
  PlaneOfficeSettingsService(const PlaneMutationService& planes,
                             LoadOfficeRolesFn load_office_roles);

  // Adds {tool, arguments} to the actions that the office does without a
  // person. A rule that the policy has is not added again.
  ServiceResult AddAllowRule(const std::string& db_path, const std::string& plane_name,
                             const std::string& default_artifacts_root,
                             const nlohmann::json& body) const;

  // See OfficeWorkOrder.
  ServiceResult UpdateWorkOrder(const std::string& db_path, const std::string& plane_name,
                                const std::string& default_artifacts_root,
                                const nlohmann::json& body) const;

 private:
  using ChangeFn = std::function<void(nlohmann::json* office)>;

  static HttpResponse AskOffice(const std::string& db_path, const std::string& plane_name);
  static ServiceResult Refusal(ServiceOutcome outcome, const std::string& code,
                               const std::string& message);
  static nlohmann::json StoredOffice(const std::string& db_path, const std::string& plane_name);
  ServiceResult Change(const std::string& db_path, const std::string& plane_name,
                       const std::string& default_artifacts_root, const ChangeFn& change) const;

  const PlaneMutationService& planes_;
  LoadOfficeRolesFn load_office_roles_;
};

}  // namespace naim::controller

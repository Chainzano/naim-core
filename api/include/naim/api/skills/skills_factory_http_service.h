#pragma once

#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/control/infra/controller_request_support.h"
#include "naim/control/skills/skills_factory_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

class SkillsFactoryHttpService final {
 public:
  SkillsFactoryHttpService(
      const ControllerRequestSupport& request_support,
      SkillsFactoryService service);

  std::optional<HttpResponse> HandleRequest(
      const std::string& db_path,
      const std::string& default_artifacts_root,
      const RoutedRequest& request) const;

 private:
  enum class Action {
    kList,
    kCreate,
    kRead,
    kUpdate,
    kDelete,
    kCreateGroup,
    kRenameGroup,
    kDeleteGroup,
    kCreateVersion,
    kReadVersion,
    kReadPackage,
    kApproveVersion,
    kRevokeVersion,
  };

  // `action`: nullptr for a wrong method.
  HttpResponse HandleLocal(const std::string& db_path,
                           const std::string& default_artifacts_root,
                           const RoutedRequest& request,
                           const Action* action) const;

  const ControllerRequestSupport& request_support_;
  SkillsFactoryService service_;
};

}  // namespace naim::controller

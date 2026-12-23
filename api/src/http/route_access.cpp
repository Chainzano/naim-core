#include "naim/api/http/route_access.h"

#include "naim/api/http/route_list.h"

namespace naim::controller {

RouteAccess::Check RouteAccess::Of(const RoutedRequest& request) {
  static const RouteList<Check> checks{
      {"system.nodes", Check::kNodeOperator},
      {"nodes.create", Check::kNodeOperator},
      {"nodes.peer-links", Check::kNodeOperator},
      {"nodes.revoke", Check::kNodeOperator},
      {"nodes.rotate-key", Check::kNodeOperator},
      {"nodes.reset-onboarding", Check::kNodeOperator},
      {"nodes.storage-role", Check::kNodeOperator},
      {"nodes.pool", Check::kNodeOperator},
      {"planes.skills.list", Check::kPlane},
      {"planes.skills.package", Check::kPlane},
      {"planes.skills.read", Check::kPlane},
      {"planes.skills.update", Check::kController},
      {"planes.skills.detach", Check::kController},
      {"planes.skills.attach", Check::kController},
      {"apps.forward", Check::kPlane},
      {"voice.listener.forward", Check::kPlane},
      {"voice.maker.forward", Check::kPlane},
      {"office.stream", Check::kPlaneOffice},
      {"office.goals.add", Check::kPlaneOffice},
      {"office.goals.cancel", Check::kPlaneOffice},
      {"office.forward", Check::kPlaneOffice},
      {"browsing.forward", Check::kPlaneBrowsing},
      {"runtime-callback.reflection", Check::kPlaneReflection},
      {"knowledge.unregister", Check::kKnowledgeVault},
      {"knowledge.forward", Check::kKnowledgeVault},
      {"knowledge.plane.forward", Check::kKnowledgeVault},
      {"chat.status", Check::kHandler},
      {"chat.models", Check::kHandler},
      {"chat.complete", Check::kHandler},
      {"chat.prepare", Check::kHandler},
      {"chat.stream", Check::kHandler},
      {"chat.sessions.list", Check::kHandler},
      {"chat.sessions.search", Check::kHandler},
      {"chat.sessions.read", Check::kHandler},
      {"chat.sessions.delete", Check::kHandler},
      {"chat.skills.run", Check::kHandler},
      {"chat.skills.context", Check::kHandler},
      {"chat.skills.package", Check::kHandler},
      {"chat.subjects.resolve", Check::kHandler},
      {"chat.memory.list", Check::kHandler},
      {"chat.memory.write", Check::kHandler},
      {"chat.memory.delete", Check::kHandler},
      {"chat.memory.search", Check::kHandler},
      {"planes.skills.jobs.list", Check::kHandler},
      {"planes.skills.jobs.read", Check::kHandler},
      {"planes.skills.jobs.cancel", Check::kHandler},
  };
  const auto* check = checks.FindPath(request);
  if (check == nullptr) {
    return request.http().path.starts_with("/api/v1/") ? Check::kController : Check::kNone;
  }
  // /api/v1/knowledge-vault without a rest is not a path of the service.
  if (const auto rest = request.arguments().find("path");
      *check == Check::kKnowledgeVault && rest != request.arguments().end() &&
      !request.arguments().contains("id") && rest->second.empty()) {
    return Check::kController;
  }
  return *check;
}

}  // namespace naim::controller

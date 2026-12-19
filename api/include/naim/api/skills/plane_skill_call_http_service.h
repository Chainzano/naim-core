#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>

#include "naim/api/http/routed_request.h"
#include "naim/control/interaction/interaction_types.h"
#include "naim/control/skills/plane_tools_service.h"
#include "naim/http/controller_http_transport.h"
#include "naim/http/controller_http_types.h"

namespace naim::controller {

// The skill call routes of a plane for client executors:
//
//   GET  /api/v1/planes/<plane>/interaction/skill-calls/<id>/packages/<sha256>
//   POST /api/v1/planes/<plane>/interaction/skill-calls/<id>/ctx
//   POST /api/v1/planes/<plane>/interaction/skill-runs
//
// The router authenticates the caller with the chat credential and gives
// the owner. A call belongs to its plane, owner and session
// (PlaneTools::OwnsCall); a call of a continued session needs
// ?session_id=<session>. skill-runs runs one skill call without a model
// turn through the plane tools loop and its placement rule.
class PlaneSkillCallHttpService final {
 public:
  // The plane tools of a plane for a request context.
  using PrepareFn = std::function<std::shared_ptr<const PlaneTools>(
      const std::string& plane_name, const InteractionRequestContext& context,
      std::optional<InteractionValidationError>* error)>;

  explicit PlaneSkillCallHttpService(PrepareFn prepare);

  // Returns nullopt when the path is not a skill call route.
  std::optional<HttpResponse> Handle(const RoutedRequest& request, const std::string& owner_kind,
                                     std::optional<int> owner_user_id) const;

 private:
  enum class Kind { kPackage, kCtx, kRun };

  PrepareFn prepare_;
};

}  // namespace naim::controller

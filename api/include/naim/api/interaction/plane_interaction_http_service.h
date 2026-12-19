#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

#include "naim/api/http/routed_request.h"
#include "naim/api/interaction/interaction_http_service.h"
#include "naim/control/auth/auth_support_service.h"
#include "naim/control/interaction/interaction_service.h"
#include "naim/control/interaction/interaction_request_contract_support.h"
#include "naim/control/interaction/interaction_request_identity_support.h"
#include "naim/control/settings/control_settings.h"
#include "naim/http/controller_http_transport.h"

namespace naim::controller {

// The chat routes of a plane: status, models, completions, sessions, external
// subjects and their memory, skill calls of client executors and skill
// creation jobs. Each route checks the caller itself.
class PlaneInteractionHttpService final {
 public:
  using BuildJsonResponseFn = std::function<HttpResponse(
      int, const nlohmann::json&, const std::map<std::string, std::string>&)>;

  PlaneInteractionHttpService(std::string db_path, AuthSupportService& auth_support,
                              InteractionHttpService& interaction_service,
                              const ControlSettings& settings,
                              BuildJsonResponseFn build_json_response);

  std::optional<HttpResponse> TryHandle(const RoutedRequest& request) const;

  // The external subject that the caller names, or an empty text.
  static std::string SubjectId(const HttpRequest& request);
  // true: the session belongs to a service account that has the scope.
  static bool HasServiceScope(naim::ControllerStore& store,
                              const naim::AuthSessionRecord& session,
                              std::string_view required_scope);

 private:
  enum class Action {
    kStatus,
    kModels,
    kComplete,
    kPrepare,
    kStream,
    kSessions,
    kSearchSessions,
    kSession,
    kSkillCall,
    kResolveSubject,
    kMemory,
    kSearchMemory,
    kJobs,
    kCancelJob,
  };

  HttpResponse ReadStatus(const RoutedRequest& routed) const;
  HttpResponse ListModels(const RoutedRequest& routed) const;
  HttpResponse HandleMemory(const RoutedRequest& routed, bool searching) const;
  HttpResponse ResolveSubject(const RoutedRequest& routed) const;
  HttpResponse HandleSkillCall(const RoutedRequest& routed) const;
  HttpResponse HandleJobs(const RoutedRequest& routed, bool cancel) const;
  HttpResponse ListSessions(const RoutedRequest& routed) const;
  HttpResponse HandleSession(const RoutedRequest& routed, bool searching) const;
  HttpResponse Complete(const RoutedRequest& routed, bool prepare_only) const;

  HttpResponse StandaloneError(const std::string& request_id, const std::string& plane_name,
                               int status_code, const std::string& code,
                               const std::string& message, bool retryable) const;

  std::string db_path_;
  AuthSupportService& auth_support_;
  InteractionHttpService& interaction_service_;
  const ControlSettings& settings_;
  BuildJsonResponseFn build_json_response_;
  InteractionContractResponder interaction_responder_;
  InteractionRequestContractSupport request_contract_support_;
  InteractionRequestIdentitySupport request_identity_support_;
};

}  // namespace naim::controller
